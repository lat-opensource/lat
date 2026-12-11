#!/usr/bin/env python3
"""Exercise the single policy switch through the installed runner and daemon."""

import configparser
from contextlib import contextmanager, suppress
import fcntl
from file_digest import file_hash
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import socket
import struct
import subprocess
import sys
import time


def main():
    if len(sys.argv) != 4:
        raise SystemExit("usage: test-latcd-single-generation.py INSTALL_PREFIX X86_GUEST WORK")
    prefix, guest, work = (Path(arg).resolve() for arg in sys.argv[1:])
    work.mkdir(mode=0o700, parents=True)
    tmp = work / "tmp"
    tmp.mkdir(mode=0o700)
    latc, latcd, runner = (prefix / "bin" / name
                          for name in ("latc", "latcd", "latx-x86_64"))
    runtime = prefix / "lib"
    sock = work / "latcd.sock"
    digest = file_hash(guest.read_bytes()).hex()
    env = {**os.environ, "LD_LIBRARY_PATH": str(runtime), "TMPDIR": str(tmp),
           "LATCD_COMPILE_TMPDIR": str(tmp), "LATX_AOT": "0", "LATX_AOT_V2": "1",
           "LATX_AOT_V2_AUTOSTART": "0", "LATX_AOT_V2_LATCD_SOCKET": str(sock),
           "LATX_AOT_V2_REPORT": "1"}
    for key in ("LATCD_SINGLE_GENERATION", "LATCD_STATIC_GROUP_BOOST",
                "LATCD_SINGLE_GEN_DIRECT_PACK", "LATC_SINGLE_GEN_DIRECT_PACK",
                "LATCD_NATIVE_SHARD_MEMORY", "LATC_NATIVE_SHARD_MEMORY",
                "LATCD_RAM_LINK_OBJECT", "LATC_RAM_LINK_OBJECT", "LATC_RAM_LINK_DIRECTORY",
                "LATCD_SINGLE_GEN_PARALLEL_PUBLICATION",
                "LATC_WRITE_PLAN_CFG", "LATC_REUSE_PLAN_CFG", "LATC_TBSET_SELECTION",
                "LATX_AOT_V2_SINGLE_GEN_COLD",
                "LATX_AOT_V2_COLD_PATH_MARKS",
                "LATX_AOT_V2_SINGLE_GEN_READ_ONLY", "LATX_AOT_V2_PRECOMPILE",
                "LATCD_TRUSTED_CACHE_IDENTITIES", "LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES"):
        env.pop(key, None)

    def run(label, args, environment, ok=True):
        result = subprocess.run(args, env=environment, capture_output=True, timeout=60)
        (work / (label + ".stdout")).write_bytes(result.stdout)
        (work / (label + ".stderr")).write_bytes(result.stderr)
        assert (result.returncode == 0) == ok, (args, result.returncode, result.stderr)
        return result

    def daemon_args(label, cache, workers=1, compiler=latc, flush_only=True):
        return [latcd, "--serve", "--socket", sock, "--cache-dir", cache,
                "--latc", compiler, "--runner", runner, "--runtime-dir", runtime,
                "--workers", str(workers), "--stats", work / (label + ".json")] + (
                    ["--flush-only"] if flush_only else [])

    @contextmanager
    def serve(label, cache, workers=1, compiler=latc, flush_only=True,
              expect_kill=False, live_cache=False, **extra):
        stats = work / (label + ".json")
        args = daemon_args(label, cache, workers, compiler, flush_only)
        if live_cache:
            args.append("--live-cache")
        with (work / (label + ".daemon.log")).open("w") as log:
            daemon = subprocess.Popen(args, env={**env, **extra},
                                      stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 15
                while not (sock.is_socket() and stats.is_file()):
                    assert daemon.poll() is None and time.monotonic() < deadline, label
                    time.sleep(0.02)
                yield daemon
            finally:
                if daemon.poll() is None:
                    daemon.terminate()
                assert daemon.wait(timeout=30) == (-signal.SIGKILL if expect_kill else 0), label
                if expect_kill:
                    with suppress(FileNotFoundError):
                        sock.unlink()

    def guest_env(cache, **extra):
        return {**env, "LATX_AOT_V2_CACHE_DIR": str(cache), **extra}

    def flush(label, ok=True):
        return run(label, [latcd, "--flush-all", "--socket", sock], env, ok=ok)

    def current(cache):
        return cache / (digest + ".current")

    def session_request(operation, session_id, participant):
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as connection:
            connection.settimeout(5)
            connection.connect(str(sock))
            connection.sendall(struct.pack("=IHHIIQQ", 0x4c415444, 4, 32,
                                           operation, 0, session_id, participant))
            reply = connection.recv(264)
        assert struct.unpack_from("=IHHi", reply) == (0x4c415452, 4, 264, 0), reply

    def identity_record(module, digest):
        st = module.stat()
        fields = (st.st_dev, st.st_ino, st.st_size, *divmod(st.st_mtime_ns, 10**9),
                  *divmod(st.st_ctime_ns, 10**9))
        name = "-".join(f"{value:x}" for value in fields) + ".blake3_256"
        record = module.parent / ".native-identities" / name
        assert record.read_text() == digest + "\n"
        return record

    def assert_pair(cache, *, has_identity=True):
        manifest = configparser.ConfigParser()
        manifest.read(current(cache))
        data = manifest["lat-aot-single-generation"]
        assert data["version"] == "6"
        module = cache / data["module"]
        assert file_hash(module.read_bytes()).hex() == data["module_blake3_256"]
        files = {path for path in cache.rglob("*") if path.is_file()}
        expected_files = {module, current(cache), cache / ".latcd.lock"}
        if has_identity:
            expected_files.add(identity_record(module, data["module_blake3_256"]))
        assert files == expected_files, files
        assert (cache / ".latcd.lock").read_bytes().startswith(b"W\n")
        return current(cache).read_bytes()

    jit = run("jit", [runner, guest], {**env, "LATX_AOT_V2": "0"}).stdout
    single = work / "single"
    with serve("default", single, flush_only=False, LATCD_COMPILE_TIMING="1"):
        raw = work / "unconfigured.tbset"
        raw.write_bytes(b"must not enter the compiler")
        rejected = run("reject-unconfigured",
                       [latcd, "--submit", "--socket", sock, "--tbset", raw, guest],
                       env, ok=False)
        assert b"requires effective configuration" in rejected.stdout + rejected.stderr
        session_id, holder, runner_id = 0xc01d, 0x01, 0x02
        session_request(12, session_id, holder)
        cold = run("cold", [runner, guest], guest_env(single,
            LATX_AOT_V2_SESSION_ID=f"{session_id:016x}",
            LATX_AOT_V2_PARTICIPANT_ID=f"{runner_id:016x}"))
        assert cold.stdout == jit, cold.stderr
        assert b"compiler_submissions=0 compiler_submission_failures=0" in cold.stderr
        assert b"source_registrations=1 source_registration_failures=0" in cold.stderr
        time.sleep(1.2)  # Longer than the default empty-session close interval.
        stats_path = work / "default.json"
        stats = json.loads(stats_path.read_text())
        assert stats["deferred_sources"] == stats["session_participants"] == 1, stats
        assert stats["queued"] == stats["compiled"] == 0, stats
        assert stats["cold_path_marks"] == 1, stats
        assert stats["source_snapshots"] == stats["deferred_bytes"] == 0, stats
        assert not current(single).exists()
        assert not list(single.rglob("*.tbset"))
        assert not list((single / ".tmp").glob("source-*"))
        assert b"mode=static-plan" not in (work / "default.daemon.log").read_bytes()
        session_request(14, session_id, holder)
        deadline = time.monotonic() + 45
        while json.loads(stats_path.read_text())["compiled"] != 1:
            assert time.monotonic() < deadline, stats_path.read_text()
            time.sleep(0.02)
        published = assert_pair(single)
    default_log = (work / "default.daemon.log").read_bytes()
    assert default_log.count(b"mode=static-plan status=ok") == 1, default_log
    assert default_log.count(b"using offline plan source=") == 1, default_log
    assert default_log.count(b"mode=full") == 1, default_log
    assert b"mode=static-discovery" not in default_log, default_log

    fallback = work / "cold-no-cfg"
    with serve("cold-no-cfg", fallback, LATC_REUSE_PLAN_CFG="0", LATCD_COMPILE_TIMING="1"):
        cold_env = guest_env(fallback)
        assert run("cold-no-cfg-guest", [runner, guest], cold_env).stdout == jit
        flush("cold-no-cfg-flush")
        assert_pair(fallback)
    fallback_log = (work / "cold-no-cfg.daemon.log").read_bytes()
    assert fallback_log.count(b"mode=static-discovery status=ok") == 1, fallback_log
    assert b"mode=static-plan" not in fallback_log, fallback_log

    failed_plan = work / "failed-cold-plan"
    broken_plan = work / "fail-source-plan-latc"
    broken_plan.write_text("#!/bin/sh\nset -eu\n"
                           'if [ "$1" = plan-source-tbset ]; then\n'
                           '    mkdir "$4.staging.failed"\n'
                           '    touch "$3" "$4.staging.failed/base.cfg"\n'
                           '    exit 1\n'
                           'fi\n'
                           f'exec {shlex.quote(str(latc))} "$@"\n')
    broken_plan.chmod(0o700)
    with serve("failed-cold-plan", failed_plan, compiler=broken_plan, LATCD_COMPILE_TIMING="1"):
        run("failed-cold-guest", [runner, guest], guest_env(failed_plan))
        flush("failed-cold-flush", ok=False)
    assert b"mode=static-plan status=failed" in (work / "failed-cold-plan.daemon.log").read_bytes()
    assert all(path.name == ".latcd.lock" for path in failed_plan.rglob("*") if path.is_file())
    assert not list(failed_plan.rglob("single-plan-*"))

    def warm(label):
        trace = work / (label + ".trace")
        tracer = shutil.which("strace")
        args = [runner, guest]
        if tracer:
            args = [tracer, "-f", "-e", "trace=network", "-o", trace] + args
        result = run(label, args, guest_env(single, LATC_STRICT_FILE_AOT="1"))
        assert result.stdout == jit and b"module=registered" in result.stderr
        assert b"compiler_submissions=0 compiler_submission_failures=0" in result.stderr
        assert b"source_registrations=0 source_registration_failures=0" in result.stderr
        if tracer:
            assert "AF_UNIX" not in trace.read_text(), trace
        assert assert_pair(single) == published

    warm("warm-stopped")
    with serve("restart", single):
        warm("warm-reachable")
        late = work / "unseen-elf"
        late.write_bytes(guest.read_bytes() + b"different source identity")
        late.chmod(0o700)
        result = run("warm-unseen-elf", [runner, late], guest_env(single))
        assert result.stdout == jit and b"aot_lookups=0" in result.stderr
        assert b"compiler_submissions=0 compiler_submission_failures=0" in result.stderr
        assert assert_pair(single) == published
        counters = json.loads((work / "restart.json").read_text())
        assert counters["single_generation"] == counters["single_generation_complete_sources"] == 1
        assert counters["compiled"] == counters["failed"] == 0

    live = work / "live"
    shutil.copytree(single, live)
    live_lock = live / ".latcd.lock"
    assert live_lock.read_bytes().startswith(b"W\n")
    third = work / "third-elf"
    third.write_bytes(guest.read_bytes() + b"third source identity")
    third.chmod(0o700)
    live_stats = work / "live.json"
    live_hold = work / "live-compiler-hold"
    live_hold.touch()
    hold_compiler = work / "live-hold-latc"
    hold_compiler.write_text(
        "#!/bin/sh\nset -eu\n"
        f"if [ \"$1\" != build-id ]; then while [ -e {shlex.quote(str(live_hold))} ]; "
        "do sleep .02; done; fi\n"
        f"exec {shlex.quote(str(latc))} \"$@\"\n")
    hold_compiler.chmod(0o700)
    with serve("live", live, flush_only=False, live_cache=True, compiler=hold_compiler):
        assert live_lock.read_bytes().startswith(b"L\n")
        assert current(live).read_bytes() == published
        frozen = run("live-explicit-warm-unseen", [runner, late],
                     guest_env(live, LATX_AOT_V2_SINGLE_GEN_READ_ONLY="1"))
        assert frozen.stdout == jit and b"source_registrations=0" in frozen.stderr
        assert json.loads(live_stats.read_text())["requests"] == 0
        def live_register(label, source):
            result = run(label, [runner, source], guest_env(live))
            assert result.stdout == jit and b"source_registrations=1 source_registration_failures=0" in result.stderr
            assert b"compiler_submissions=0 compiler_submission_failures=0" in result.stderr

        try:
            live_register("live-unseen-1", late)
            deadline = time.monotonic() + 45
            while not json.loads(live_stats.read_text())["active_jobs"]:
                assert time.monotonic() < deadline
                time.sleep(0.02)
            live_register("live-unseen-2", third)
            while not json.loads(live_stats.read_text())["queue_depth"]:
                assert time.monotonic() < deadline
                time.sleep(0.02)
            live_register("live-unseen-duplicate", third)
            assert json.loads(live_stats.read_text())["deduplicated"] == 1
        finally:
            live_hold.unlink()
        for count, source in enumerate((late, third), 1):
            deadline = time.monotonic() + 45
            while (stats := json.loads(live_stats.read_text()))["compiled"] < count:
                assert stats["failed"] == 0 and time.monotonic() < deadline, stats
                time.sleep(0.02)
            assert live_lock.read_bytes().startswith(b"L\n")
            assert (live / (file_hash(source.read_bytes()).hex() + ".current")).is_file()
        assert current(live).read_bytes() == published
        assert len(list(live.glob("*.current"))) == 3
    with serve("live-restart", live, flush_only=False, live_cache=True):
        for count, source in enumerate((guest, late, third)):
            result = run(f"live-reuse-{count}", [runner, source], guest_env(live))
            assert result.stdout == jit and b"module=registered" in result.stderr
            assert b"source_registrations=0 source_registration_failures=0" in result.stderr
        stats = json.loads((work / "live-restart.json").read_text())
        assert stats["compiled"] == stats["failed"] == stats["requests"] == 0, stats

    def trusted_warm(label, enabled, hits):
        environment = guest_env(single, LATC_STRICT_FILE_AOT="1")
        if enabled is not None:
            environment["LATX_AOT_V2_TRUSTED_CACHE_IDENTITIES"] = str(int(enabled))
        result = run(label, [runner, guest], environment)
        assert result.stdout == jit and b"module=registered" in result.stderr
        assert b"compiler_submissions=0 compiler_submission_failures=0" in result.stderr
        reports = [line for line in result.stderr.splitlines()
                   if b"trusted native module identity hits" in line]
        assert [int(line.split(b"count=")[-1]) for line in reports] == (
            [] if enabled is False else [hits])

    identities = single / ".native-identities"
    trusted_warm("trusted-default-publication", None, 1)
    record, = identities.glob("*.blake3_256")
    record.unlink()
    identities.rmdir()
    with serve("trusted-backfill-disabled", single, LATCD_TRUSTED_CACHE_IDENTITIES="0"):
        assert assert_pair(single, has_identity=False) == published
    trusted_warm("trusted-missing", None, 0)
    with serve("trusted-backfill", single):
        counters = json.loads((work / "trusted-backfill.json").read_text())
        assert counters["single_generation_complete_sources"] == 1
        assert counters["requests"] == counters["compiled"] == counters["failed"] == 0
    record, = identities.glob("*.blake3_256")
    module, = single.glob("*.so")
    expected_record = file_hash(module.read_bytes()).hex().encode() + b"\n"
    assert record.read_bytes() == expected_record
    original = record.stat()
    with serve("trusted-idempotent", single, LATCD_TRUSTED_CACHE_IDENTITIES="1"):
        status = record.stat()
        assert (status.st_ino, status.st_mtime_ns, status.st_ctime_ns) == (
            original.st_ino, original.st_mtime_ns, original.st_ctime_ns)
    trusted_warm("trusted-disabled-with-record", False, 0)
    trusted_warm("trusted-hit", True, 1)
    record.write_bytes(b"0" * 64 + b"\n")
    trusted_warm("trusted-wrong-digest", True, 0)
    record.write_bytes(b"invalid\n")
    trusted_warm("trusted-malformed-record", True, 0)
    with serve("trusted-repair", single):
        assert record.read_bytes() == expected_record

    run("refuse-multi-on-single", daemon_args("wrong-mode", single),
        {**env, "LATCD_SINGLE_GENERATION": "0"}, ok=False)
    assert assert_pair(single) == published
    v4_copy = work / "v4-copy"
    v4_copy.mkdir(mode=0o700)
    for path in list(single.glob("*.current")) + list(single.glob("*.so")):
        shutil.copy2(path, v4_copy / path.name)
    run("refuse-multi-on-untagged-v4", daemon_args("wrong-mode", v4_copy),
        {**env, "LATCD_SINGLE_GENERATION": "0"}, ok=False)
    assert current(v4_copy).read_bytes() == published

    multi = work / "multi"
    with serve("multi", multi, LATCD_SINGLE_GENERATION="0", LATCD_SINGLE_GEN_DIRECT_PACK="1"):
        assert run("multi-cold", [runner, guest], guest_env(multi)).stdout == jit
        flush("multi-flush")
        legacy = current(multi).read_bytes()
        assert json.loads(legacy)["version"] in (6, 7)
    assert b"direct pack shards=" not in (work / "multi.daemon.log").read_bytes()
    run("refuse-single-on-multi", daemon_args("wrong-mode", multi), env, ok=False)
    assert current(multi).read_bytes() == legacy

    interrupted = work / "interrupted"
    failpoint = work / "fail-after-rename"
    failpoint.touch()
    with serve("interrupted", interrupted,
               LATCD_TEST_FAIL_AFTER_SINGLE_CURRENT_RENAME=str(failpoint)):
        run("interrupted-cold", [runner, guest], guest_env(interrupted))
        flush("interrupted-flush", ok=False)
        assert current(interrupted).exists()
        assert (interrupted / ".latcd.lock").read_bytes().startswith(b"S\n")
    assert b"direct pack shards=" in (work / "interrupted.daemon.log").read_bytes()
    with serve("recovered", interrupted):
        assert_pair(interrupted)
        assert json.loads((work / "recovered.json").read_text())["compiled"] == 0

    # Clear-cache offline publication must need neither guest execution nor
    # keys observed at runtime. Use the runner solely to query its effective config.
    offline = work / "offline"
    rootfs = work / "rootfs"
    rootfs.mkdir()
    shutil.copy2(guest, rootfs / guest.name)
    effective = work / "effective.bin"
    run("effective", [runner, "--latc-translation-config-single",
                       "--latc-translation-config-out", effective,
                       "-L", rootfs, rootfs / guest.name], env)

    def mark_paths(data, sid, participant, seal=True):
        fds = [os.memfd_create(name, os.MFD_ALLOW_SEALING)
               for name in ("paths", "effective")]
        try:
            for fd, payload, immutable in zip(fds, (data, effective.read_bytes()), (seal, True)):
                os.write(fd, payload)
                if immutable:
                    fcntl.fcntl(fd, fcntl.F_ADD_SEALS,
                                fcntl.F_SEAL_WRITE | fcntl.F_SEAL_GROW | fcntl.F_SEAL_SHRINK)
            with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as connection:
                connection.settimeout(5)
                connection.connect(str(sock))
                connection.sendmsg([struct.pack("=IHHIIQQ", 0x4c415444, 4, 32,
                                               23, 100, sid, participant)],
                                   [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack("ii", *fds))])
                reply = connection.recv(264)
            return struct.unpack_from("=i", reply, 8)[0]
        finally:
            for fd in fds:
                os.close(fd)

    path_cache = work / "paths"
    with serve("paths", path_cache):
        sid, participant = 0xa07, 0x01
        absent = os.fsencode(work / "absent") + b"\0"
        assert mark_paths(absent, sid, participant) == 1
        session_request(12, sid, participant)
        assert mark_paths(absent, sid, participant, seal=False) == 1
        assert mark_paths(absent[:-1], sid, participant) == 1
        assert mark_paths(absent + b"relative\0", sid, participant) == 1
        stats_path = work / "paths.json"
        assert json.loads(stats_path.read_text())["cold_path_marks"] == 0
        assert mark_paths(absent + absent, sid, participant) == 0
        stats = json.loads(stats_path.read_text())
        assert stats["cold_path_marks"] == stats["deferred_sources"] == 1, stats
        assert stats["source_snapshots"] == stats["cold_path_failures"] == 0, stats
        flush("missing-path", ok=False)
        assert json.loads(stats_path.read_text())["cold_path_failures"] == 1
        assert not list(path_cache.glob("*.current"))

    static = work / "static.tbset"
    run("static", [latc, "emit-static-tbset", guest, "-o", static,
                   "--translation-config", effective], env)
    module, = single.glob("*.so")
    missing = run("cold-static-missing", [latc, "missing-module-tbset", module, static,
                  "-o", work / "cold-static-missing.tbset"], env)
    assert b"missing_tb_keys=0\n" in missing.stdout
    precompile = [latcd, "--precompile", "--socket", sock, "--x86-rootfs", rootfs,
                  "--latc", latc, "--jobs", "1", "--translation-config"]
    invalid = work / "invalid.bin"
    invalid.write_bytes(effective.read_bytes()[:-1])
    with serve("offline", offline, LATCD_SINGLE_GEN_DIRECT_PACK="0",
               LATCD_TRUSTED_CACHE_IDENTITIES="0"):
        run("offline-invalid", precompile + [invalid, "/" + guest.name], env, ok=False)
        assert not current(offline).exists()
        out = run("offline-precompile", precompile + [effective, "/" + guest.name], env)
        assert b"compiled=1\nfailed=0" in out.stdout
        checked = assert_pair(offline, has_identity=False)
        module, = offline.glob("*.so")
        missing = run("offline-missing", [latc, "missing-module-tbset", module, static,
                      "-o", work / "offline-missing.tbset"], env)
        assert b"missing_tb_keys=0\n" in missing.stdout
        run("offline-invalid-warm", precompile + [invalid, "/" + guest.name], env, ok=False)
        assert assert_pair(offline, has_identity=False) == checked
    result = run("offline-warm", [runner, guest], guest_env(offline, LATC_STRICT_FILE_AOT="1"))
    assert result.stdout == jit and b"module=registered" in result.stderr
    assert b"direct pack shards=" not in (work / "offline.daemon.log").read_bytes()

    direct_options = {"LATC_TBPLAN_BATCH_SIZE": "1"}
    direct = work / "direct"
    with serve("direct", direct, **direct_options, LATCD_RAM_LINK_OBJECT="0"):
        out = run("direct-precompile", precompile + [effective, "/" + guest.name], env)
        assert b"compiled=1\nfailed=0" in out.stdout
        assert_pair(direct)
    direct_log = (work / "direct.daemon.log").read_bytes()
    match = re.search(rb"latc: direct pack shards=(\d+)", direct_log)
    assert match and int(match[1]) > 1, direct_log
    assert b"latc: RAM link " not in direct_log, direct_log
    result = run("direct-warm", [runner, guest], guest_env(direct, LATC_STRICT_FILE_AOT="1"))
    assert result.stdout == jit and b"module=registered" in result.stderr
    assert not list(tmp.iterdir()), list(tmp.iterdir())

    # Holding the native reservation must not block the linker or prevent
    # publishing a complete module when the default RAM link path is busy.
    ram_busy = work / "ram-busy"
    with latc.open("rb") as slot:
        fcntl.flock(slot, fcntl.LOCK_EX | fcntl.LOCK_NB)
        with serve("ram-busy", ram_busy, **direct_options):
            out = run("ram-busy-precompile", precompile + [effective, "/" + guest.name], env)
            assert b"compiled=1\nfailed=0" in out.stdout
            assert_pair(ram_busy)
    busy_log = (work / "ram-busy.daemon.log").read_bytes()
    assert b"direct pack shards=" in busy_log, busy_log
    have_tools = all(shutil.which(tool, path="/usr/bin:/bin")
                     for tool in ("flock", "unshare", "prlimit", "findmnt"))
    reason = b"memory_slot_busy" if have_tools else b"tools"
    assert b"latc: RAM link fallback=" + reason + b"\n" in busy_log, busy_log
    result = run("ram-busy-warm", [runner, guest], guest_env(ram_busy, LATC_STRICT_FILE_AOT="1"))
    assert result.stdout == jit and b"module=registered" in result.stderr
    assert not list(tmp.iterdir()), list(tmp.iterdir())

    def wait_for(predicate):
        deadline = time.monotonic() + 15
        while not predicate():
            assert time.monotonic() < deadline
            time.sleep(0.02)

    ready = work / "scratch-ready"
    sentinel = work / "scratch-sentinel"
    sentinel.touch()
    probe = work / "scratch-compiler"
    probe.write_text("#!/bin/sh\nset -eu\n"
                     'if [ "$1" = compile-module ]; then\n'
                     '    mkdir "$TMPDIR/nested"\n'
                     '    : >"$TMPDIR/nested/output"\n'
                     '    mkfifo "$TMPDIR/nested/gate"\n'
                     f'    ln -s {shlex.quote(str(sentinel))} "$TMPDIR/nested/symlink"\n'
                     f'    printf "%s\\n%s\\n" "$$" "$TMPDIR" >{shlex.quote(str(ready))}\n'
                     '    read token <"$TMPDIR/nested/gate"\n'
                     'fi\n'
                     f'exec {shlex.quote(str(latc))} "$@"\n')
    probe.chmod(0o700)

    def start_scratch(label):
        with suppress(FileNotFoundError):
            ready.unlink()
        args = precompile + [effective, "/" + guest.name]
        with (work / (label + ".client.log")).open("wb") as log:
            client = subprocess.Popen(args, env=env, stdout=log, stderr=log)
        wait_for(lambda: ready.is_file() and len(ready.read_text().splitlines()) == 2)
        pid, scratch = ready.read_text().splitlines()
        scratch = Path(scratch)
        assert scratch.parent == tmp and scratch.name.startswith("latcd-job.")
        assert (scratch / "nested/output").is_file()
        return client, int(pid), scratch

    cancelled = work / "scratch-cancel"
    with serve("scratch-cancel", cancelled, compiler=probe):
        client, pid, scratch = start_scratch("scratch-cancel")
        os.killpg(pid, signal.SIGKILL)
        assert client.wait(timeout=15) != 0
        wait_for(lambda: not scratch.exists())
        assert not current(cancelled).exists() and not list(cancelled.rglob("*.so"))
        assert list(cancelled.rglob("*.static.tbset"))
    assert sentinel.is_file()

    restarted = work / "scratch-restart"
    unrelated = tmp / "latcd-job.manual"
    unrelated.mkdir(mode=0o700)
    (unrelated / "keep").touch()
    orphan = None
    try:
        with serve("scratch-before-restart", restarted, compiler=probe, expect_kill=True) as daemon:
            client, orphan, scratch = start_scratch("scratch-before-restart")
            daemon.kill()
            assert client.wait(timeout=15) != 0
        with serve("scratch-after-restart", restarted):
            assert (scratch / "nested/output").is_file()
            os.killpg(orphan, signal.SIGKILL)
            orphan = None
            wait_for(lambda: not scratch.exists())
            assert sentinel.is_file() and (unrelated / "keep").is_file()
            assert not current(restarted).exists() and not list(restarted.rglob("*.so"))
    finally:
        if orphan is not None:
            try:
                os.killpg(orphan, signal.SIGKILL)
            except ProcessLookupError:
                pass
    (unrelated / "keep").unlink()
    unrelated.rmdir()

    before_current = work / "direct-before-current"
    before_fault = work / "before-current-fault"
    before_fault.touch()
    with serve("direct-before-current", before_current, **direct_options,
               LATCD_TEST_FAIL_BEFORE_MANIFEST=str(before_fault)):
        run("direct-publish-failed", precompile + [effective, "/" + guest.name], env, ok=False)
        assert not current(before_current).exists()
        assert not list(before_current.rglob("*.so"))
        assert not (before_current / ".native-identities").exists()
    failure_log = (work / "direct-before-current.daemon.log").read_bytes()
    assert b"direct pack shards=" in failure_log, failure_log
    assert b"injected failure before single-generation current rename" in failure_log, failure_log

    # Call the installed compiler script directly to fault a private shard
    # after Stage1 exports it, while preserving the real supervisor fd handoff.
    shim = work / "direct-corrupt-latc"
    shim.write_text("#!/bin/sh\nset -eu\n"
                    'if [ "$1" = emit-aot-v2-shards ]; then\n'
                    '    test -s "$2/shard-0.native"\n'
                    '    : > "$2/shard-0.native"\n'
                    'fi\n'
                    f'exec {shlex.quote(str(latc))} "$@"\n')
    shim.chmod(0o700)
    broken = work / "broken.so"
    isolated = work / "direct-corrupt-tmp"
    isolated.mkdir(mode=0o700)
    compile_script = prefix / "libexec/latc/scripts/compile-aot-v2-module.sh"
    compile_env = {**env, "TMPDIR": str(isolated), "LATC_TRUSTED_SOURCE_BLAKE3_256": digest,
                   "LATC_TBPLAN_BATCH_SIZE": "1", "LATC_SINGLE_GEN_CONFIG_VERIFY": str(effective),
                   "LATC_SINGLE_GEN_PUBLISH_REQUESTS": str(static)}
    modules = []
    build_ids = set()
    for label, options in (("disabled", {"LATC_SINGLE_GEN_DIRECT_PACK": "0"}),
                           ("default", {}), ("disk", {"LATC_NATIVE_SHARD_MEMORY": "0"}),
                           ("repeated", {})):
        target = work / f"compare-{label}" / "module.so"
        target.parent.mkdir()
        compiled = run(f"direct-compare-{label}",
                       [compile_script, latc, runner, guest, runtime, target, static],
                       {**compile_env, **options})
        assert (b"direct pack shards=" in compiled.stderr) == (label != "disabled")
        notes = run(f"direct-notes-{label}", ["readelf", "-n", target], env).stdout
        ids = re.findall(rb"Build ID: ([0-9a-f]{40})$", notes, re.MULTILINE)
        assert len(ids) == 1 and ids[0] not in build_ids, notes
        build_ids.add(ids[0])
        build_id = bytes.fromhex(ids[0].decode("ascii"))
        payload = target.read_bytes()
        assert payload.count(build_id) == 1
        modules.append(payload.replace(build_id, bytes(len(build_id))))
    assert all(module == modules[0] for module in modules)
    rejected = run("direct-corrupt", [compile_script, shim, runner, guest, runtime, broken, static],
                   {**compile_env, "LATC_NATIVE_SHARD_MEMORY": "0"}, ok=False)
    assert b"native image is truncated" in rejected.stderr, rejected.stderr
    assert not broken.exists() and not list(isolated.iterdir())

    # Hold the first export at its output open so the cancellation test can
    # observe two actual shard children before disconnecting the client.
    stage1 = work / "overlap-stage1.la64"
    run("overlap-stage1", [latc, "compile", guest, "-o", stage1,
                          "--runner", runner, "--ranges-only"], env)
    overlap_env = {**env, "LATC_TRUSTED_SOURCE_BLAKE3_256": digest,
                   "LATC_STAGE1_PRIVATE_NATIVE": "1",
                   "LATC_STAGE1_PACK_COMPILER": str(latc),
                   "LATC_NATIVE_SHARD_MEMORY": "0",
                   "LATC_SINGLE_GEN_CONFIG_VERIFY": str(effective),
                   "LATC_NATIVE_ALLOW_MISSING": "1", "LATC_AOT_THREADS": "2"}
    for failure in ("export-error", "client-disconnect"):
        shard_work = work / ("overlap-" + failure)
        plan = shard_work / "plan"
        plan.mkdir(parents=True, mode=0o700)
        (shard_work / "parts").write_text("exact-static static-0.tbset\n"
                                          "exact-static static-1.tbset\n")
        for index in range(2):
            shutil.copyfile(static, plan / f"static-{index}.tbset")
        first = shard_work / "shard-0.native"
        if failure == "export-error":
            first.mkdir()
        else:
            os.mkfifo(first, 0o600)
        with (shard_work / "supervisor.log").open("w") as log:
            supervisor = subprocess.Popen([stage1, "--latc-sealed-stage1-supervise",
                                           shard_work, str(os.getpid())], env=overlap_env,
                                          stdout=log, stderr=log)
            request = [stage1, "--latc-sealed-stage1-request", shard_work,
                       str(supervisor.pid)]
            children = Path(f"/proc/{supervisor.pid}/task/{supervisor.pid}/children")
            try:
                if failure == "export-error":
                    run("overlap-export-error", request + ["compile-shards", plan, "direct"],
                        overlap_env, ok=False)
                    assert not children.read_text().split()
                    assert not (shard_work / "shard-1.native").exists()
                    run("overlap-stop-after-error", request, overlap_env)
                    assert supervisor.wait(timeout=5) == 0
                else:
                    with subprocess.Popen(request + ["compile-shards", plan, "direct"],
                                          env=overlap_env, stdout=log, stderr=log) as client:
                        try:
                            deadline = time.monotonic() + 10
                            while True:
                                pids = children.read_text().split()
                                if len(pids) == 2:
                                    break
                                assert client.poll() is None and time.monotonic() < deadline, pids
                                time.sleep(0.01)
                        finally:
                            client.terminate()
                            client.wait(timeout=5)
                    assert supervisor.wait(timeout=5) != 0
                    assert all(not Path(f"/proc/{pid}").exists() for pid in pids), pids
                    assert not (shard_work / "shard-1.native").exists()
            finally:
                if supervisor.poll() is None:
                    supervisor.kill()
                    supervisor.wait(timeout=5)

    batch = work / "batch"
    variant = rootfs / "second-guest"
    variant.write_bytes(guest.read_bytes() + b"second source\n")
    variant.chmod(guest.stat().st_mode & 0o777)
    manifest = work / "guest-paths.txt"
    manifest.write_text(f"/{guest.name}\n/{variant.name}\n/{guest.name}\n")
    batch_precompile = [latcd, "--precompile-manifest", "--socket", sock,
                        "--x86-rootfs", rootfs, "--latc", latc, "--jobs", "2"]
    sources = {digest: rootfs / guest.name,
               file_hash(variant.read_bytes()).hex(): variant}
    stale_stage = batch / ".tmp" / "single-stage-ABC123"
    for directory in (batch, stale_stage.parent, stale_stage):
        directory.mkdir(mode=0o700)
    (stale_stage / "module.so").write_bytes(b"interrupted compiler output")
    stage_records = work / "batch-stage-records"
    stage_records.mkdir(mode=0o700)
    staging_latc = work / "staging-latc"
    staging_latc.write_text("#!/bin/sh\nset -eu\n"
                            "if [ \"$1\" = compile-module ]; then\n"
                            "  test \"$3\" = -o\n"
                            "  printf '%s\\n' \"$4\" > " + shlex.quote(str(stage_records)) +
                            "/\"$LATC_TRUSTED_SOURCE_BLAKE3_256\"\n"
                            "  test -d \"${4%/*}\" && test ! -e \"$4\"\n"
                            "fi\n"
                            f"exec {shlex.quote(str(latc))} \"$@\"\n")
    staging_latc.chmod(0o700)
    with serve("batch", batch, workers=2, compiler=staging_latc,
               LATCD_COMPILE_TIMING="1"):
        assert not stale_stage.exists()
        run("batch-no-config", batch_precompile + [manifest], env, ok=False)
        args = batch_precompile + ["--translation-config", effective, manifest]
        out = run("batch-precompile", args, env).stdout
        assert b"precompile_elfs=2\n" in out and b"compiled=2\nfailed=0\n" in out, out
        staging_outputs = {Path((stage_records / sha).read_text().strip()) for sha in sources}
        assert len(staging_outputs) == 2, staging_outputs
        for output in staging_outputs:
            assert output.name == "module.so" and output.parent.parent == batch / ".tmp", output
            assert re.fullmatch(r"single-stage-[A-Z0-9]{6}", output.parent.name), output
        assert not list((batch / ".tmp").glob("single-stage-*"))
        contents = {batch / ".latcd.lock"}
        for sha, source in sources.items():
            index = batch / f"{sha}.current"
            reader = configparser.ConfigParser()
            reader.read(index)
            data = reader["lat-aot-single-generation"]
            assert data["version"] == "6"
            module = batch / data["module"]
            assert file_hash(module.read_bytes()).hex() == data["module_blake3_256"]
            contents.update((index, module, identity_record(module, data["module_blake3_256"])))
            tbset = work / f"{source.name}.static.tbset"
            run(f"batch-static-{source.name}", [latc, "emit-static-tbset", source,
                "-o", tbset, "--translation-config", effective], env)
            missing = run(f"batch-missing-{source.name}", [latc, "missing-module-tbset",
                module, tbset, "-o", work / f"{source.name}.missing.tbset"], env)
            assert b"missing_tb_keys=0\n" in missing.stdout
        assert {p for p in batch.rglob("*") if p.is_file()} == contents
        out = run("batch-cache-hit", args, env).stdout
        assert b"cache_hits=2\ncompiled=0\nfailed=0\n" in out, out
    scheduling = (work / "batch.daemon.log").read_text()
    assert "pending_tail=1 running_threads=0" in scheduling, scheduling
    for source in sources.values():
        result = run(f"batch-warm-{source.name}", [runner, source],
                     guest_env(batch, LATC_STRICT_FILE_AOT="1"))
        assert result.stdout == jit and b"module=registered" in result.stderr

    online = os.sysconf("SC_NPROCESSORS_ONLN")
    if online >= 6:
        large = rootfs / "large-guest"
        shutil.copy2(guest, large)
        with large.open("r+b") as stream:
            stream.truncate(8 * variant.stat().st_size)
        large_sha = file_hash(large.read_bytes()).hex()
        three_roots = work / "three-roots.txt"
        three_roots.write_text(f"/{guest.name}\n/{variant.name}\n/{large.name}\n")
        slow_latc = work / "slow-latc"
        slow_latc.write_text("#!/bin/sh\n"
                             "if [ \"$1\" != build-id ]; then sleep 1; fi\n"
                             f"exec {shlex.quote(str(latc))} \"$@\"\n")
        slow_latc.chmod(0o700)
        args = batch_precompile[:-1] + ["3", "--translation-config", effective, three_roots]
        base_threads = min(8, online // 3)
        boosted_threads = max(4, base_threads)
        for setting, heavy_threads in ((None, boosted_threads), ("0", base_threads),
                                       ("1", boosted_threads)):
            label = f"group-boost-{setting or 'default'}"
            cache = work / label
            options = {"LATCD_COMPILE_TIMING": "1"}
            if setting is not None:
                options["LATCD_STATIC_GROUP_BOOST"] = setting
            with serve(label, cache, workers=3, compiler=slow_latc, **options):
                result = run(label, args, env)
                assert b"compiled=3\nfailed=0\n" in result.stdout, result.stdout
            log = (work / f"{label}.daemon.log").read_text()
            assigned = dict(re.findall(r"timing compiler source=([0-9a-f]+) .*? threads=(\d+) ", log))
            expected = {sha: "1" for sha in sources}
            expected[large_sha] = str(heavy_threads)
            assert assigned == expected, (assigned, expected, log)
            assert "latcd: shard export slot " not in log, log
            assert len(list(cache.glob("*.current"))) == len(list(cache.glob("*.so"))) == 3

    offline_interrupted = work / "offline-interrupted"
    failpoint.touch()
    with serve("offline-interrupted", offline_interrupted,
               LATCD_TEST_FAIL_AFTER_SINGLE_CURRENT_RENAME=str(failpoint)):
        run("offline-interrupted", precompile + [effective, "/" + guest.name], env, ok=False)
        assert current(offline_interrupted).exists()
        _, = (offline_interrupted / ".tbsets").glob("*.static.tbset")
    interrupted_stage = offline_interrupted / ".tmp" / "single-stage-ABCD01"
    interrupted_stage.mkdir(mode=0o700)
    interrupted_module, = offline_interrupted.glob("*.so")
    os.link(interrupted_module, interrupted_stage / "module.so")
    assert interrupted_module.stat().st_nlink == 2
    with serve("offline-recovered", offline_interrupted):
        assert not interrupted_stage.exists()
        assert_pair(offline_interrupted)
        assert json.loads((work / "offline-recovered.json").read_text())["compiled"] == 0

    # Seed the on-disk state that a previous runtime cold request would leave
    # before publication. An offline retry must not union it into its inputs.
    mixed = work / "mixed"
    config = configparser.ConfigParser()
    config.read_string(checked.decode())
    config_sha = config["lat-aot-single-generation"]["config_sha256"]
    with serve("mixed", mixed):
        pending = mixed / ".tbsets" / f"{digest}-{config_sha}.tbset"
        pending.parent.mkdir(mode=0o700, exist_ok=True)
        shutil.copy2(static, pending)
        rejected = run("offline-mixed", precompile + [effective, "/" + guest.name], env, ok=False)
        assert b"different request origin" in rejected.stdout + rejected.stderr
        assert list(pending.parent.iterdir()) == [pending]
        assert not current(mixed).exists()
        assert json.loads((work / "mixed.json").read_text())["compiled"] == 0
    print("test-latcd-single-generation: PASS default v4, offline/batch warm, trusted identities, recovery, and explicit multi")


if __name__ == "__main__":
    main()
