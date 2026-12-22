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


REQUEST_MAGIC = 0x4C415444
RESPONSE_SIZE = 264
SUBMIT_KEYS = 1
SESSION_ATTACH = 12
SESSION_DETACH = 14
SUBMIT_SESSION_KEYS = 15


def request(socket_path, operation, request_id, sequence,
            source=None, tbset=None, priority=100):
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    connection.connect(str(socket_path))
    payload = struct.pack("=IHHIIQQ", REQUEST_MAGIC, 4, 32, operation,
                          priority, request_id, sequence)
    source_fd = tbset_fd = -1
    try:
        fds = []
        if source is not None:
            source_fd = os.open(source, os.O_RDONLY)
            fds.append(source_fd)
        if tbset is not None:
            tbset_fd = os.open(tbset, os.O_RDONLY)
            fds.append(tbset_fd)
        ancillary = []
        if fds:
            ancillary = [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                          array.array("i", fds))]
        connection.sendmsg([payload], ancillary)
        response = connection.recv(RESPONSE_SIZE)
        assert len(response) == RESPONSE_SIZE, len(response)
        magic, version, size, status = struct.unpack_from("=IHHi", response)
        assert (magic, version, size, status) == (0x4C415452, 4, 264, 0)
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


def check_plan_cfg_publication(prefix, guest, work):
    """Use real modules to check replay, restart, and pre-commit rollback."""
    work.mkdir(mode=0o700)
    latc = prefix / "bin/latc"
    latcd = prefix / "bin/latcd"
    runner = prefix / "bin/latx-x86_64"
    source_sha = file_hash(guest.read_bytes()).hex()
    initial, late = work / "initial.tbset", work / "late.tbset"
    entry = make_keys(latc, guest, initial)[0][0]
    tb_key_set.write_key_set(guest, late, {(entry + 5, 3), (entry + 10, 3)})
    env = {**os.environ, "LD_LIBRARY_PATH": str(prefix / "lib"),
           "TMPDIR": str(work), "LATCD_COMPILE_TMPDIR": str(work),
           "LATCD_COMPILE_TIMING": "1", "LATC_REUSE_STAGE1_BUNDLE": "1",
           "LATC_STAGE1_CFG_MODE": "ranges", "LATC_TBSET_SELECTION": "bounded"}
    for name in ("LATCD_SINGLE_GENERATION", "LATCD_EXPERIMENT_SEALED_STAGE1",
                 "LATCD_SINGLE_GEN_DIRECT_PACK", "LATC_SINGLE_GEN_DIRECT_PACK",
                 "LATC_WRITE_PLAN_CFG", "LATC_REUSE_PLAN_CFG", "LATC_TBPLAN_BATCH_SIZE"):
        env.pop(name, None)
    socket_path = work / "latcd.sock"
    failpoint = work / "fail-before-manifest"

    def run(label, command, environment=env, ok=True):
        result = subprocess.run(command, env=environment, capture_output=True,
                                timeout=60)
        (work / f"{label}.json").write_text(json.dumps({
            "argv": list(map(str, command)), "status": result.returncode}) + "\n")
        (work / f"{label}.stdout").write_bytes(result.stdout)
        (work / f"{label}.stderr").write_bytes(result.stderr)
        assert (result.returncode == 0) == ok, (command, result.stderr, result.stdout)
        return result.stdout

    @contextmanager
    def serve(label, cache, compatibility=False, **overrides):
        daemon_env = {**env, "LATCD_TEST_FAIL_BEFORE_MANIFEST": str(failpoint),
                      **overrides}
        if compatibility:
            daemon_env["LATCD_SINGLE_GENERATION"] = "0"
        stats = work / f"{label}.stats.json"
        with (work / f"{label}.daemon.log").open("w") as log:
            daemon = subprocess.Popen([
                latcd, "--serve", "--socket", socket_path, "--cache-dir", cache,
                "--latc", latc, "--runner", runner, "--runtime-dir", prefix / "lib",
                "--stats", stats, "--workers", "1", "--flush-only",
            ], env=daemon_env, stdout=log, stderr=log)
            try:
                wait_for(socket_path.is_socket, timeout=10)
                yield stats
            finally:
                daemon.terminate()
                assert daemon.wait(timeout=30) == 0
                if socket_path.exists():
                    socket_path.unlink()

    def submit_flush(label, keys, ok=True):
        run(label + "-submit", [latcd, "--submit", "--socket", socket_path,
                               "--tbset", keys, guest])
        run(label + "-flush", [latcd, "--flush-source", "--socket", socket_path,
                              guest], ok=ok)

    def snapshot(label, cache):
        current = cache / f"{source_sha}.current"
        before = current.read_bytes()
        contents = json.loads(before)
        digests = {name: file_hash((cache / name).read_bytes()).hex()
                   for name in (contents[field] for field in ("module", "native", "tbset"))}
        (work / f"{label}.current").write_bytes(before)
        (work / f"{label}.files.json").write_text(json.dumps(digests) + "\n")
        return before, digests

    jit = run("jit", [runner, guest], {**env, "LATX_AOT": "0", "LATX_AOT_V2": "0"})

    def warm(label, cache):
        stats = work / f"{label}.stats.json"
        warm_env = {**env, "LATX_AOT": "0", "LATX_AOT_V2": "1",
                    "LATX_AOT_V2_CACHE_DIR": str(cache),
                    "LATX_AOT_V2_LATCD_SOCKET": str(work / "absent.sock"),
                    "LATX_AOT_V2_AUTOSTART": "0", "LATX_AOT_V2_REPORT": "1",
                    "LATC_DISABLE_PRETRANSLATE": "1", "LATC_STRICT_FILE_AOT": "1",
                    "LATC_STATS_OUT": str(stats)}
        assert run(label, [runner, guest], warm_env) == jit
        log = (work / f"{label}.stderr").read_text()
        assert "module=registered" in log and "compiler_submissions=0" in log
        assert read_stats(stats)["runtime_file_tb_gen_attempts"] == 0

    def configured_cold(label, cache, ok=True):
        run(label + "-guest", [runner, guest],
            {**env, "LATX_AOT": "0", "LATX_AOT_V2": "1",
             "LATX_AOT_V2_CACHE_DIR": str(cache), "LATX_AOT_V2_LATCD_SOCKET": str(socket_path)})
        run(label + "-flush", [latcd, "--flush-all", "--socket", socket_path], ok=ok)

    def single_files(cache):
        return {p.name: file_hash(p.read_bytes()).hex()
                for suffix in (".current", ".so") for p in cache.glob("*" + suffix)}

    default = work / "default"
    with serve("default-missing", default, LATC_WRITE_PLAN_CFG="0",
               LATC_REUSE_PLAN_CFG="1") as stats:
        configured_cold("default-missing", default, ok=False)
        assert read_stats(stats)["failed"] == 1
        assert not list(default.glob("*.current"))
    assert "base CFG reuse requires" in (work / "default-missing.daemon.log").read_text()

    with serve("default-publish-fault", default) as stats:
        failpoint.touch()
        configured_cold("default-publish-fault", default, ok=False)
        assert not failpoint.exists() and read_stats(stats)["failed"] == 1
        assert not single_files(default)
        assert not list(work.glob("latc-aot-v2-compile.*"))
        assert not list(work.glob("latc-native.*"))
    log = (work / "default-publish-fault.daemon.log").read_text()
    assert "native_shard_pack_ms=" in log and "injected failure before single-generation current rename" in log

    with serve("default-cold", default) as stats:
        configured_cold("default-cold", default)
        assert read_stats(stats)["compiled"] == 1 and read_stats(stats)["single_generation"] == 1
        original = single_files(default)
        assert len(original) == 2
    log = (work / "default-cold.daemon.log").read_text()
    assert "mode=artifact" in log and "shard_compile_ms=" in log
    assert log.count("sealed Stage1 verified_bytes=") == 1
    assert "sealed Stage1 shard_binding_ns=" in log
    assert "native_shard_pack_ms=" in log and "direct pack shards=" in log
    assert "native_materialize_ms=" not in log and "native_merge_materialize_ms=" not in log
    with serve("default-restart", default) as stats:
        warm("default-online-warm", default)
        counters = read_stats(stats)
        assert counters["compiled"] == 0 and counters["failed"] == 0 and counters["cache_hits"] == 0
        assert single_files(default) == original
    warm("default-warm", default)

    fused = work / "fused"
    fused_options = {"LATC_TBPLAN_BATCH_SIZE": "1", "LATCD_SINGLE_GEN_DIRECT_PACK": "0"}
    with serve("fused-fault", fused, **fused_options) as stats:
        failpoint.touch()
        configured_cold("fused-fault", fused, ok=False)
        assert not failpoint.exists() and read_stats(stats)["failed"] == 1
        assert not single_files(fused)
    log = (work / "fused-fault.daemon.log").read_text()
    assert "native_merge_materialize_ms=" in log
    with serve("fused", fused, **fused_options) as stats:
        configured_cold("fused", fused)
        assert read_stats(stats)["compiled"] == 1 and len(single_files(fused)) == 2
    log = (work / "fused.daemon.log").read_text()
    assert "native_merge_materialize_ms=" in log and "native_materialize_ms=" not in log
    assert not list(work.glob("latc-native.*"))
    warm("fused-warm", fused)

    compat = work / "compat"
    with serve("compat-fail", compat, compatibility=True) as stats:
        submit_flush("compat-cold", initial)
        assert read_stats(stats)["single_generation"] == 0
        original = snapshot("compat-cold", compat)
        failpoint.touch()
        submit_flush("compat-fail", late, ok=False)
        assert not failpoint.exists() and read_stats(stats)["failed"] == 1
        assert snapshot("compat-after-failure", compat) == original
    log = (work / "compat-fail.daemon.log").read_text()
    assert "mode=artifact" in log and "sealed Stage1 shard_binding_ns=" in log
    assert "native_materialize_ms=" not in log and "native_merge_materialize_ms=" not in log
    assert "injected failure before manifest commit" in log
    warm("compat-failed-warm", compat)
    with serve("compat-recovery", compat, compatibility=True) as stats:
        submit_flush("compat-recovery", late)
        recovered = snapshot("compat-recovery", compat)
        assert recovered != original
        assert json.loads(recovered[0])["published_sequence"] > json.loads(original[0])["published_sequence"]
        assert not any((compat / name).exists() for name in original[1])
        assert read_stats(stats)["compiled"] == 1 and read_stats(stats)["failed"] == 0
        expected = {(entry + offset, 3) for offset in (0, 5, 10)}
        assert expected <= current_keys(compat, source_sha)
        module = compat / json.loads(recovered[0])["module"]
        keys = work / "recovered-module.tbset"
        run("compat-keys", [latc, "emit-module-tbset", module, "-o", keys])
        assert expected <= set(tb_key_set.read_key_set(keys)[2])
    log = (work / "compat-recovery.daemon.log").read_text()
    assert "mode=incremental status=ok" in log and "role=emit_aot_v2" not in log
    assert log.count("sealed Stage1 verified_bytes=") == 1
    assert "sealed Stage1 shard_binding_ns=" in log
    warm("compat-recovered-warm", compat)

    control = work / "control"
    with serve("control", control, compatibility=True,
               LATC_REUSE_PLAN_CFG="0", LATCD_EXPERIMENT_SEALED_STAGE1="0") as stats:
        submit_flush("control", initial)
        assert read_stats(stats)["compiled"] == 1
    log = (work / "control.daemon.log").read_text()
    assert any("mode=full" in line and "role=emit_aot_v2" in line
               for line in log.splitlines())
    assert "sealed Stage1" not in log
    assert not list(work.glob("latc-aot-v2-compile.*"))
    print("test-latcd-pipeline: PASS plan-CFG default restart/zero-delta and compatibility rollback/recovery")


def check_offline_plan(prefix, guest, work):
    work.mkdir(mode=0o700)
    rootfs = work / 'rootfs'
    rootfs.mkdir()
    app, sibling = rootfs / 'app', rootfs / 'sibling'
    app.write_bytes(guest.read_bytes() + b'offline main')
    sibling.write_bytes(guest.read_bytes())
    manifest = work / 'roots'
    manifest.write_text('/app\n/sibling\n')
    sibling_manifest = work / 'sibling-root'
    sibling_manifest.write_text('/sibling\n')
    online = os.sysconf('SC_NPROCESSORS_ONLN')
    latc, latcd, runner = (prefix / 'bin' / n for n in ('latc', 'latcd', 'latx-x86_64'))
    runtime = prefix / 'lib'
    env = {**os.environ, 'LD_LIBRARY_PATH': str(runtime), 'TMPDIR': str(work),
           'LATCD_COMPILE_TMPDIR': str(work), 'LATX_AOT': '0', 'LATX_AOT_V2': '1',
           'LATX_AOT_V2_AUTOSTART': '0', 'LATCD_SINGLE_GENERATION': '1',
           'LATCD_COMPILE_TIMING': '1', 'LATC_TBSET_SELECTION': 'bounded',
           'LATC_TBPLAN_BATCH_SIZE': '1'}
    for name in ('LATCD_OFFLINE_CFG_REUSE', 'LATCD_OFFLINE_SOURCE_REUSE',
                 'LATC_WRITE_PLAN_CFG', 'LATC_REUSE_PLAN_CFG'):
        env.pop(name, None)
    config = work / 'effective.bin'
    app.chmod(0o700)
    subprocess.run([runner, '--latc-translation-config-single',
                    '--latc-translation-config-out', config, app],
                   env=env, check=True, stdout=subprocess.PIPE, timeout=20)
    source_sha = file_hash(app.read_bytes()).hex()
    disabled = ('daemon-disabled', 'client-disabled', 'artifact-disabled', 'artifact-default-disabled')
    parallel_modes = ('parallel', 'parallel-failure', 'parallel-reservation')
    for mode in ('sibling-fail', 'success', 'source-reuse-disabled', 'source-changed',
                 *parallel_modes, 'worker-timeout', 'worker-crash',
                 'queue-retry', 'client-exit', 'shutdown', *disabled):
        test = work / mode
        test.mkdir()
        wrapper, cache, stats = (test / n for n in ('latc', 'cache', 'stats.json'))
        wrapper.write_text(f'''#!/usr/bin/env python3
import os, pathlib, signal, sys, time
args = sys.argv[1:]
real, mode = {str(latc)!r}, {mode!r}
pidfile = pathlib.Path({str(test / 'pid')!r})
if args[0] == 'plan-offline-tbset':
    pidfile.write_text(str(os.getpid()))
    workers = args[args.index('--cfg-workers') + 1] if '--cfg-workers' in args else '1'
    (pidfile.parent / 'cfg-workers').write_text(workers)
    if mode == 'parallel-failure':
        sys.exit(7)
    if mode == 'parallel-reservation':
        deadline = time.monotonic() + 20
        while not (pidfile.parent / 'release-cfg').exists():
            if time.monotonic() >= deadline:
                sys.exit(8)
            time.sleep(0.02)
    if mode == 'worker-timeout':
        args[args.index('--gate-timeout-ms') + 1] = '150'
if args[0] == 'emit-static-tbset' and pathlib.Path(args[1]).name == 'app':
    if mode == 'parallel-failure':
        assert not list((pidfile.parent / 'cache' / '.tmp').glob('offline-*'))
if args[0] == 'emit-static-tbset' and pathlib.Path(args[1]).name == 'sibling':
    if mode == 'source-changed':
        assert pidfile.exists()
        with pathlib.Path(args[1]).with_name('app').open('ab') as app:
            app.write(b' changed after offline discovery')
    if mode == 'sibling-fail':
        assert pidfile.exists()
        os.kill(int(pidfile.read_text()), 0)
        sys.exit(7)
    if mode == 'worker-timeout':
        time.sleep(0.5)
    if mode == 'worker-crash':
        os.kill(int(pidfile.read_text()), signal.SIGKILL)
        time.sleep(0.5)
    if mode in ('client-exit', 'shutdown'):
        (pidfile.parent / 'sibling-entered').touch()
        time.sleep(15)
os.execv(real, [real] + args)
''')
        wrapper.chmod(0o700)
        socket_path = work / 'off.sock'
        log_path = test / 'daemon.log'
        limits = ['--max-jobs', '1'] if mode == 'queue-retry' else []
        daemon_env, client_env = env.copy(), env.copy()
        if mode == 'daemon-disabled':
            daemon_env['LATCD_OFFLINE_CFG_REUSE'] = '0'
        if mode == 'source-reuse-disabled':
            daemon_env['LATCD_OFFLINE_SOURCE_REUSE'] = '0'
        if mode == 'client-disabled':
            client_env['LATCD_OFFLINE_CFG_REUSE'] = '0'
        if mode == 'artifact-disabled':
            daemon_env['LATC_WRITE_PLAN_CFG'] = '0'
        if mode == 'artifact-default-disabled':
            daemon_env['LATC_REUSE_PLAN_CFG'] = '0'
        with log_path.open('wb') as log:
            daemon = subprocess.Popen([latcd, '--serve', '--socket', socket_path,
                '--cache-dir', cache, '--latc', wrapper, '--runner', runner,
                '--runtime-dir', runtime, '--stats', stats, '--workers', '1', '--flush-only'] + limits,
                env=daemon_env, stdout=log, stderr=log)
            try:
                wait_for(socket_path.is_socket, timeout=10)
                cmd = [latcd, '--precompile-manifest', '--socket', socket_path,
                       '--x86-rootfs', rootfs, '--latc', wrapper, '--jobs',
                       '4' if mode in parallel_modes else '2' if mode == 'queue-retry' else '1',
                       '--translation-config', config, manifest]
                if mode in ('client-exit', 'shutdown'):
                    client = subprocess.Popen(cmd, env=client_env, start_new_session=True)
                    try:
                        wait_for((test / 'sibling-entered').is_file, timeout=10)
                        pid = int((test / 'pid').read_text())
                        assert Path(f'/proc/{pid}').exists()
                        if mode == 'shutdown':
                            daemon.terminate()
                            assert daemon.wait(timeout=10) == 0
                    finally:
                        os.killpg(client.pid, signal.SIGKILL)
                        assert client.wait(timeout=10) == -signal.SIGKILL
                    wait_for(lambda: not list((cache / '.tmp').glob('offline-*')) and
                             not Path(f'/proc/{pid}').exists(), timeout=5)
                    assert read_stats(stats)['queued'] == 0
                    assert not list(cache.glob('*.current'))
                    continue
                if mode == 'parallel-reservation' and online >= 4:
                    with subprocess.Popen(cmd, env=client_env, stdout=subprocess.PIPE,
                                          stderr=subprocess.PIPE) as client:
                        try:
                            wait_for((test / 'cfg-workers').is_file, timeout=10)
                            sibling_env = {**client_env, 'LATCD_OFFLINE_CFG_REUSE': '0'}
                            sibling_cmd = cmd[:-1] + [sibling_manifest]
                            with subprocess.Popen(sibling_cmd, env=sibling_env,
                                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE) as peer:
                                try:
                                    if online > 4:
                                        stdout, stderr = peer.communicate(timeout=15)
                                        assert peer.returncode == 0 and b'compiled=1' in stdout, stderr
                                        assert f'running_threads=4 online={online} compiler_threads={min(8, online - 4)}' in log_path.read_text()
                                    else:
                                        wait_for(lambda: read_stats(stats).get('queued') == 1, timeout=10)
                                        assert 'timing scheduler decision' not in log_path.read_text()
                                finally:
                                    (test / 'release-cfg').touch()
                                if online == 4:
                                    stdout, stderr = peer.communicate(timeout=15)
                                    assert peer.returncode == 0 and b'compiled=1' in stdout, stderr
                            stdout, stderr = client.communicate(timeout=40)
                            result = subprocess.CompletedProcess(cmd, client.returncode, stdout, stderr)
                        finally:
                            if client.poll() is None:
                                client.kill()
                else:
                    if mode == 'parallel-reservation':
                        (test / 'release-cfg').touch()
                    result = subprocess.run(cmd, env=client_env, capture_output=True, timeout=40)
                (test / 'batch.log').write_bytes(result.stdout + result.stderr)
                assert result.returncode == (1 if mode in ('sibling-fail', 'source-changed')
                                              else 0), result.stderr
                if mode in disabled:
                    assert not (test / 'pid').exists(), mode
                else:
                    pid = int((test / 'pid').read_text())
                    wait_for(lambda: not list((cache / '.tmp').glob('offline-*')) and
                             not Path(f'/proc/{pid}').exists(), timeout=5)
                    workers = int((test / 'cfg-workers').read_text())
                    expected_workers = 4 if mode in parallel_modes and online >= 4 else 1
                    assert workers == expected_workers, (mode, workers)
                counters = read_stats(stats)
                log_text = log_path.read_text()
                reused = 'latc: using offline plan source=' + source_sha
                snapshot = 'latcd: timing offline source snapshot reused source=' + source_sha
                if mode == 'sibling-fail':
                    assert counters['queued'] == counters['compiled'] == 0, counters
                    assert b'submit=' not in result.stdout
                    assert not list(cache.glob('*.current'))
                    assert reused not in log_text
                elif mode == 'source-changed':
                    assert counters['compiled'] == 1 and not counters['failed'], counters
                    sibling_sha = file_hash(sibling.read_bytes()).hex()
                    assert [p.stem for p in cache.glob('*.current')] == [sibling_sha]
                    assert b'submit failed for /app' in result.stderr and snapshot not in log_text
                else:
                    assert counters['compiled'] == 2 and not counters['failed'], counters
                    assert len(list(cache.glob('*.current'))) == len(list(cache.glob('*.so'))) == 2
                    assert not list(cache.glob('*.tbset'))
                    assert not [path for path in cache.glob('*.native*')
                                if path.name != '.native-identities']
                    count = 1 if mode in ('success', 'source-reuse-disabled', 'parallel',
                                         'parallel-reservation', 'queue-retry') else 0
                    assert log_text.count(reused) == count, log_text
                    if mode == 'success':
                        assert log_text.count(snapshot) == 1, log_text
                    if mode == 'source-reuse-disabled':
                        assert snapshot not in log_text
                    if mode == 'queue-retry':
                        assert counters['queue_full'] > 0, counters
                    if mode in ('success', 'parallel'):
                        assert log_text.count(f'cfg_analysis source={source_sha} mode=full') == 1, log_text
                        warm = subprocess.run(cmd, env=env, capture_output=True, timeout=40)
                        assert warm.returncode == 0 and b'cache_hits=2' in warm.stdout, warm.stderr
                        assert read_stats(stats)['compiled'] == 2
                        wait_for(lambda: not list((cache / '.tmp').glob('offline-*')), timeout=5)
            finally:
                if daemon.poll() is None:
                    daemon.terminate()
                assert daemon.wait(timeout=20) == 0
                if mode == 'source-changed':
                    app.write_bytes(guest.read_bytes() + b'offline main')
    print('test-latcd-offline-plan: PASS serial/parallel reuse, reservation, fallback, opt-outs, '
          'zero submit, timeout, crash, cache hit, queue retry, client exit and shutdown')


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
            'reuse_stage1': os.getenv('LATC_REUSE_STAGE1_BUNDLE'),
            'stage1_mode': os.getenv('LATC_STAGE1_CFG_MODE'),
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
        "LATCD_SINGLE_GENERATION": "0",
        "LATC_REUSE_STAGE1_BUNDLE": "0",
        "LATC_STAGE1_CFG_MODE": "full",
    })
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
        request(socket_path, SESSION_ATTACH, session, participant)
        request(socket_path, SUBMIT_SESSION_KEYS, session, 1001, source,
                work / "initial.tbset")
        request(socket_path, SESSION_DETACH, session, participant)
        wait_for(lambda: (work / "entered-1").exists(), timeout=30)
        request(socket_path, SUBMIT_KEYS, 1002, 2, source,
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

        request(socket_path, SUBMIT_KEYS, 1003, 3, source,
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
        request(socket_path, SESSION_ATTACH, first_session, first_participant)
        request(socket_path, SUBMIT_SESSION_KEYS, first_session, 2001, shared,
                work / "shared-1.tbset")
        request(socket_path, SESSION_ATTACH, second_session, second_participant)
        request(socket_path, SUBMIT_SESSION_KEYS, second_session, 2002, shared,
                work / "shared-2.tbset")
        request(socket_path, SESSION_DETACH, first_session, first_participant)
        wait_for(lambda: read_stats(stats_path).get("session_close_events", 0) >= 1 and
                 read_stats(stats_path).get("sessions_active") == 1, timeout=10)
        assert compile_count.read_text() == "2"
        request(socket_path, SUBMIT_SESSION_KEYS, second_session, 2003, shared,
                work / "shared-3.tbset")
        request(socket_path, SESSION_DETACH, second_session, second_participant)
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
        request(socket_path, SESSION_ATTACH, retry_session, retry_participant)
        request(socket_path, SUBMIT_SESSION_KEYS, retry_session, 3001,
                retry, work / "retry.tbset")
        request(socket_path, SESSION_DETACH, retry_session, retry_participant)
        wait_for(lambda: read_stats(stats_path).get("failed") == 1 and
                 read_stats(stats_path).get("active_jobs") == 0, timeout=30)
        assert not (cache / f"{retry_sha}.current").exists()
        time.sleep(0.2)
        request(socket_path, SUBMIT_KEYS, 3002, 2, retry,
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
        request(socket_path, SESSION_ATTACH, restart_session,
                restart_participant)
        request(socket_path, SUBMIT_SESSION_KEYS, restart_session, 4001,
                restart, work / "restart.tbset")
        request(socket_path, SESSION_DETACH, restart_session,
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
        request(socket_path, SUBMIT_KEYS, 4002, 2, restart,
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

    records = [json.loads(line) for line in compile_log.read_text().splitlines()]
    assert [record["count"] for record in records] == [1, 2, 3, 4, 5, 6, 7], records
    assert all(record["reuse_stage1"] == "0" for record in records), records
    assert all(record["stage1_mode"] == "full" for record in records), records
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
    check_plan_cfg_publication(prefix, guest, work / "replay")
    check_offline_plan(prefix, guest, work / "off")


if __name__ == "__main__":
    main()
