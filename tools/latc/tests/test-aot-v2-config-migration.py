#!/usr/bin/env python3
"""Exercise cross-config reuse, publication fallback, and recovery."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

TEST_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TEST_DIR))
from file_digest import file_hash
import tb_key_set
from latcd_config import capture_config

WRAPPER = r'''#!/usr/bin/env python3
import json, os, pathlib, subprocess, sys
root = pathlib.Path(__WORK__)
real = __REAL__
args = sys.argv[1:]
if args and args[0] == 'compile-module':
    record = {
        'args': args,
        'native_base': os.environ.get('LATC_NATIVE_BASE'),
        'native_base_module': os.environ.get('LATC_NATIVE_BASE_MODULE'),
        'native_output': os.environ.get('LATC_NATIVE_OUTPUT'),
        'migrate_config': os.environ.get('LATC_NATIVE_MIGRATE_CONFIG'),
        'migration_tbset': os.environ.get('LATC_MIGRATION_TBSET'),
        'pack_observed_tbset': os.environ.get('LATC_PACK_OBSERVED_TBSET'),
    }
    with (root / 'compile-log.jsonl').open('a') as stream:
        stream.write(json.dumps(record) + '\n')
    if (root / 'fail-compile').exists():
        print('wrapper: injected compiler failure', file=sys.stderr)
        sys.exit(77)
    result = subprocess.run([real, *args], env=os.environ)
    if result.returncode == 0:
        output = pathlib.Path(args[args.index('-o') + 1])
        native_output = os.environ.get('LATC_NATIVE_OUTPUT')
        if (root / 'corrupt-module').exists():
            output.write_bytes(output.read_bytes()[:16])
        if native_output and (root / 'corrupt-native').exists():
            pathlib.Path(native_output).write_bytes(
                pathlib.Path(native_output).read_bytes()[:16])
    sys.exit(result.returncode)
os.execv(real, [real, *args])
'''


def run(command, env, check=True, timeout=180):
    result = subprocess.run([str(arg) for arg in command], env=env,
                            capture_output=True, text=True, timeout=timeout)
    if check and result.returncode != 0:
        raise AssertionError((command, result.returncode,
                              result.stdout, result.stderr))
    return result


def digest_file(path):
    return file_hash(Path(path).read_bytes()).hex()


def usage():
    print(f'usage: {sys.argv[0]} INSTALL_PREFIX X86_GUEST WORK', file=sys.stderr)
    raise SystemExit(2)


def main():
    if len(sys.argv) != 4:
        usage()
    prefix, guest, work = (Path(arg).resolve() for arg in sys.argv[1:4])
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(mode=0o700, parents=True)
    cache = work / 'cache'
    socket = work / 'latcd.sock'
    stats = work / 'stats.json'
    compiler_tmp = work / 'compiler'
    compiler_tmp.mkdir(mode=0o700)
    wrapper = work / 'gated-latc'
    wrapper.write_text(WRAPPER.replace('__WORK__', repr(str(work))).replace(
        '__REAL__', repr(str(prefix / 'bin/latc'))))
    wrapper.chmod(0o700)
    compile_log = work / 'compile-log.jsonl'
    latc = prefix / 'bin/latc'
    latcd = prefix / 'bin/latcd'
    runner = prefix / 'bin/latx-x86_64'
    runtime = prefix / 'lib'
    tests = TEST_DIR
    os.environ['LATC_TEST_FILE_DIGEST'] = str(latc)

    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('LAT', 'SAVE_XMM'))}
    env.update({
        'PATH': '/usr/bin:/bin',
        'HOME': str(work),
        'TMPDIR': str(work),
        'LD_LIBRARY_PATH': str(runtime),
        'LATC_SCRIPT_DIR': str(prefix / 'libexec/latc/scripts'),
        'LATC_TEST_FILE_DIGEST': str(latc),
        'LATCD_COMPILE_TMPDIR': str(compiler_tmp),
        'LATC_DISABLE_PRETRANSLATE': '1',
    })
    source_sha = digest_file(guest)

    def read_stats(path=stats):
        return json.loads(Path(path).read_text())

    def wait_for(predicate, timeout=90):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                if predicate():
                    return
            except (FileNotFoundError, json.JSONDecodeError, KeyError):
                pass
            time.sleep(0.05)
        raise AssertionError(('timeout', read_stats()))

    def start_daemon(stats_path, *, flush_only=True):
        if socket.exists():
            socket.unlink()
        log = (work / f'daemon-{stats_path.stem}.log').open('w')
        proc = subprocess.Popen([
            str(latcd), '--serve', '--socket', str(socket),
            '--cache-dir', str(cache), '--latc', str(wrapper),
            '--runner', str(runner), '--runtime-dir', str(runtime),
            '--stats', str(stats_path), '--workers', '1',
            *(['--flush-only'] if flush_only else []),
            '--negative-ms', '100',
        ], env=env, stdout=log, stderr=log)
        wait_for(lambda: socket.is_socket(), 15)
        return proc, log

    def stop_daemon(proc, log):
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=15)
        log.close()
        assert proc.returncode == 0, proc.returncode

    def flush_all():
        return run([latcd, '--flush-all', '--socket', socket], env,
                   check=False)

    def settle(min_compiled=-1, min_failed=-1, stats_path=stats, timeout=90):
        deadline = time.monotonic() + timeout
        last = None
        stable = 0
        while time.monotonic() < deadline:
            flushed = flush_all()
            if min_failed >= 0:
                assert 'status=0' in flushed.stdout or 'status=3' in flushed.stdout, \
                    (flushed.stdout, flushed.stderr)
            else:
                assert flushed.returncode == 0 and 'status=0' in flushed.stdout, \
                    (flushed.stdout, flushed.stderr)
            wait_for(lambda: (lambda s: s['active_jobs'] == 0 and
                              s['queue_depth'] == 0)(read_stats(stats_path)))
            current_stats = read_stats(stats_path)
            if current_stats['compiled'] < min_compiled or \
                    current_stats['failed'] < min_failed:
                last = None
                time.sleep(0.05)
                continue
            key = (current_stats['compiled'], current_stats['failed'],
                   current_stats['cache_hits'])
            if key == last:
                stable += 1
            else:
                last = key
                stable = 0
            if stable >= 3:
                return current_stats
            time.sleep(0.05)
        raise AssertionError(('compile did not settle', read_stats(stats_path)))

    def submit(guest_path, tbset, config, expected=0):
        deadline = time.monotonic() + 10
        while True:
            result = run([
                latcd, '--submit', '--socket', socket,
                '--tbset', tbset, '--translation-config', config, guest_path,
            ], env, check=False)
            if expected == 0 and 'status=7' in result.stdout and \
                    time.monotonic() < deadline:
                time.sleep(0.15)
                continue
            break
        if expected == 0:
            assert result.returncode == 0 and 'status=0' in result.stdout, \
                (result.returncode, result.stdout, result.stderr)
        else:
            assert result.returncode != 0 and 'status=0' not in result.stdout, \
                (result.returncode, result.stdout, result.stderr)
        return result

    def capture(guest_path, path, cvt):
        capture_config(runner, guest_path, path,
                       env | {'LATX_CVT_OPT': str(cvt)})

    def run_guest_auto(guest_path, cvt):
        guest_env = env | {
            'LATX_AOT': '0', 'LATX_AOT_V2': '1',
            'LATX_AOT_V2_AUTOSTART': '1',
            'LATX_AOT_V2_CACHE_DIR': str(cache),
            'LATX_AOT_V2_LATCD_SOCKET': str(socket),
            'LATX_AOT_V2_REPORT': '1', 'LATX_CVT_OPT': str(cvt),
        }
        return run([runner, guest_path], guest_env)

    def run_guest_load(guest_path, cvt, expect_registered=True):
        guest_env = env | {
            'LATX_AOT': '0', 'LATX_AOT_V2': '1',
            'LATX_AOT_V2_AUTOSTART': '0',
            'LATX_AOT_V2_CACHE_DIR': str(cache),
            'LATX_AOT_V2_LATCD_SOCKET': str(work / 'missing.sock'),
            'LATX_AOT_V2_TRACK_MISSES': '1',
            'LATX_AOT_V2_REPORT': '1', 'LATX_CVT_OPT': str(cvt),
        }
        result = run([runner, guest_path], guest_env)
        if expect_registered:
            assert 'module=registered' in result.stderr, result.stderr
            assert 'miss_tracking=1' in result.stderr, result.stderr
            assert ' file_dispatch_misses=0 ' in result.stderr, result.stderr
            assert 'jit_fallbacks=0' in result.stderr, result.stderr
            assert re.search(r'aot_lookups=[1-9][0-9]*', result.stderr), \
                result.stderr
        else:
            assert 'module=rejected' in result.stderr, result.stderr
            assert 'effective configuration mismatch' in result.stderr, \
                result.stderr
            assert 'module=registered' not in result.stderr, result.stderr
        return result

    def current_manifest():
        path = cache / f'{source_sha}.current'
        return path, json.loads(path.read_text())

    def snapshot_generation():
        manifest_path, manifest = current_manifest()
        files = [cache / manifest['module'], cache / manifest['native'],
                 cache / manifest['tbset']]
        return manifest_path.read_bytes(), {p.name: digest_file(p) for p in files}

    def compile_attempts():
        if not compile_log.exists():
            return []
        return [json.loads(line) for line in compile_log.read_text().splitlines()]

    config_a = work / 'config-a'
    config_b = work / 'config-b'
    capture(guest, config_a, 1)
    capture(guest, config_b, 0)
    assert config_a.read_bytes() != config_b.read_bytes()

    daemon, daemon_log = start_daemon(stats)
    try:
        before = read_stats()
        cold = run_guest_auto(guest, 1)
        assert cold.returncode == 0, cold.stderr
        after = settle(before['compiled'] + 1)
        assert after['compiled'] > before['compiled']
        manifest_path, manifest_a = current_manifest()
        tbset_a = cache / manifest_a['tbset']
        module_a = cache / manifest_a['module']
        native_a = cache / manifest_a['native']
        assert module_a.is_file() and native_a.is_file() and tbset_a.is_file()
        _, _, keys_a = tb_key_set.read_key_set(tbset_a)
        assert len(keys_a) >= 3, keys_a
        observed = work / 'observed.tbset'
        shutil.copyfile(tbset_a, observed)

        extra_tbset = work / 'extra.tbset'
        run([sys.executable, tests / 'make-symbol-tbset.py', guest,
             'config_extra', extra_tbset], env)
        _, _, extra_keys = tb_key_set.read_key_set(extra_tbset)
        assert extra_keys and not set(extra_keys) & set(keys_a), \
            (extra_keys, keys_a)
        union_path = work / 'union.tbset'
        union_keys = set(keys_a) | set(extra_keys)
        tb_key_set.write_key_set(guest, union_path, union_keys)
        assert set(tb_key_set.read_key_set(union_path)[2]) == union_keys

        # Same configuration must hit without recompiling.
        hit_before = read_stats()
        submit(guest, observed, config_a)
        hit_after = settle(hit_before['compiled'])
        assert hit_after['compiled'] == hit_before['compiled'], hit_after
        assert hit_after['cache_hits'] > hit_before['cache_hits'], hit_after

        # Same configuration with a new key must compile and cover the union.
        add_before = read_stats()
        submit(guest, union_path, config_a)
        add_after = settle(add_before['compiled'] + 1)
        assert add_after['compiled'] == add_before['compiled'] + 1, \
            (add_before, add_after)
        assert add_after['config_migrations'] == add_before['config_migrations']
        manifest_path, manifest_a = current_manifest()
        assert run([latc, 'validate-module-tbset', cache / manifest_a['module'],
                    union_path], env, check=False).returncode == 0
        assert set(tb_key_set.read_key_set(
            cache / manifest_a['tbset'])[2]) == union_keys

        # Compiler failure must preserve the active generation and retry full.
        stable_generation = snapshot_generation()
        attempts_before = len(compile_attempts())
        (work / 'fail-compile').touch()
        fail_before = read_stats()
        submit(guest, union_path, config_b)
        failed = settle(min_failed=fail_before['failed'] + 1)
        assert failed['compiled'] == fail_before['compiled'], failed
        assert snapshot_generation() == stable_generation
        attempts = compile_attempts()[attempts_before:]
        assert len(attempts) == 2, attempts
        assert attempts[0]['migrate_config'] == '1' and attempts[0]['native_base']
        assert attempts[1]['native_base'] is None
        (work / 'fail-compile').unlink()
        run_guest_load(guest, 1)

        # Corrupted module output must fail validation and keep the old generation.
        attempts_before = len(compile_attempts())
        (work / 'corrupt-module').touch()
        fail_before = read_stats()
        submit(guest, union_path, config_b)
        failed = settle(min_failed=fail_before['failed'] + 1)
        assert failed['compiled'] == fail_before['compiled'], failed
        assert snapshot_generation() == stable_generation
        assert len(compile_attempts()[attempts_before:]) == 2
        (work / 'corrupt-module').unlink()

        # Corrupted native output must fail validation and keep the old generation.
        attempts_before = len(compile_attempts())
        (work / 'corrupt-native').touch()
        fail_before = read_stats()
        submit(guest, union_path, config_b)
        failed = settle(min_failed=fail_before['failed'] + 1)
        assert failed['compiled'] == fail_before['compiled'], failed
        assert snapshot_generation() == stable_generation
        assert len(compile_attempts()[attempts_before:]) == 1
        (work / 'corrupt-native').unlink()

        # Configuration A -> B performs partial reuse and full key coverage.
        attempts_before = len(compile_attempts())
        before_b = read_stats()
        submit(guest, union_path, config_b)
        after_b = settle(before_b['compiled'] + 1)
        attempts = compile_attempts()[attempts_before:]
        assert len(attempts) == 1, attempts
        assert attempts[0]['migration_tbset'] == attempts[0]['pack_observed_tbset']
        assert attempts[0]['migration_tbset']
        assert after_b['compiled'] == before_b['compiled'] + 1
        assert after_b['failed'] == before_b['failed']
        for key in ('config_migrations', 'config_migration_partial'):
            assert after_b[key] == before_b[key] + 1, (key, before_b, after_b)
        assert after_b['config_migration_reuse'] == before_b['config_migration_reuse']
        assert after_b['config_migration_full'] == before_b['config_migration_full']
        retained = (after_b['config_migration_retained_keys'] -
                    before_b['config_migration_retained_keys'])
        compiled_keys = (after_b['config_migration_compile_keys'] -
                         before_b['config_migration_compile_keys'])
        assert retained > 0 and compiled_keys > 0, (retained, compiled_keys)
        assert retained + compiled_keys == len(union_keys), \
            (retained, compiled_keys, len(union_keys))
        _, manifest_b = current_manifest()
        assert manifest_b['config_sha256'] != manifest_a['config_sha256']
        assert manifest_b['module'] != manifest_a['module']
        assert run([latc, 'validate-module-tbset', cache / manifest_b['module'],
                    union_path], env, check=False).returncode == 0
        run_guest_load(guest, 0)
        run_guest_load(guest, 1, expect_registered=False)

        # Same configuration B hits; switching back to A also partially reuses.
        hit_b = read_stats()
        submit(guest, union_path, config_b)
        hit_b_after = settle(hit_b['compiled'])
        assert hit_b_after['compiled'] == hit_b['compiled']
        assert hit_b_after['cache_hits'] > hit_b['cache_hits']

        before_a = read_stats()
        submit(guest, union_path, config_a)
        after_a = settle(before_a['compiled'] + 1)
        assert after_a['compiled'] == before_a['compiled'] + 1
        assert after_a['config_migrations'] == before_a['config_migrations'] + 1
        assert after_a['config_migration_partial'] == \
            before_a['config_migration_partial'] + 1
        retained_back = (after_a['config_migration_retained_keys'] -
                         before_a['config_migration_retained_keys'])
        compile_back = (after_a['config_migration_compile_keys'] -
                        before_a['config_migration_compile_keys'])
        assert retained_back > 0 and compile_back > 0
        assert retained_back + compile_back == len(union_keys)
        _, manifest_a2 = current_manifest()
        assert manifest_a2['config_sha256'] != manifest_b['config_sha256']
        assert run([latc, 'validate-module-tbset', cache / manifest_a2['module'],
                    union_path], env, check=False).returncode == 0
        run_guest_load(guest, 1)

        # Invalid configuration and TB sets are rejected before publication.
        stable_generation = snapshot_generation()
        invalid_config = work / 'invalid.config'
        invalid_config.write_bytes(config_a.read_bytes()[:16])
        requests_before = read_stats()['requests']
        submit(guest, union_path, invalid_config, expected=1)
        invalid_tbset = work / 'invalid.tbset'
        invalid_tbset.write_bytes(union_path.read_bytes()[:12])
        submit(guest, invalid_tbset, config_a, expected=1)
        assert read_stats()['requests'] == requests_before
        assert snapshot_generation() == stable_generation
    finally:
        stop_daemon(daemon, daemon_log)

    # Daemon restart must recover the published configuration without compiling.
    daemon_calls_before = len(compile_attempts())
    restart_stats = work / 'restart-stats.json'
    daemon, daemon_log = start_daemon(restart_stats)
    try:
        stable_generation = snapshot_generation()
        before_restart = read_stats(restart_stats)
        submit(guest, union_path, config_a)
        after_restart = settle(before_restart['compiled'], stats_path=restart_stats)
        assert after_restart['compiled'] == 0, after_restart
        assert after_restart['cache_hits'] > before_restart['cache_hits'], \
            after_restart
        assert len(compile_attempts()) == daemon_calls_before
        assert snapshot_generation() == stable_generation
        run_guest_load(guest, 1)
    finally:
        stop_daemon(daemon, daemon_log)

    # The default service has no exact-pack input. Its migration still
    # needs every observed key, even when all keys came from the previous run.
    cache = work / 'streaming-cache'
    streaming_stats = work / 'streaming-stats.json'
    daemon, daemon_log = start_daemon(streaming_stats, flush_only=False)
    try:
        run_guest_auto(guest, 1)
        settle(1, stats_path=streaming_stats)
        _, first = current_manifest()
        initial_keys = set(tb_key_set.read_key_set(cache / first['tbset'])[2])
        assert initial_keys == set(keys_a)
        attempts_before = len(compile_attempts())
        run_guest_auto(guest, 0)
        migrated = settle(2, stats_path=streaming_stats)
        attempts = compile_attempts()[attempts_before:]
        assert len(attempts) == 1, attempts
        assert attempts[0]['migrate_config'] == '1'
        assert attempts[0]['migration_tbset']
        assert attempts[0]['pack_observed_tbset'] is None
        assert migrated['failed'] == 0, migrated
        assert migrated['config_migration_partial'] == 1, migrated
        assert migrated['config_migration_full'] == 0, migrated
        kept = migrated['config_migration_retained_keys']
        rebuilt = migrated['config_migration_compile_keys']
        assert kept > 0 and rebuilt > 0 and kept + rebuilt == len(initial_keys)
        _, second = current_manifest()
        assert second['config_sha256'] != first['config_sha256']
        assert set(tb_key_set.read_key_set(cache / second['tbset'])[2]) == initial_keys
        run([latc, 'validate-module-tbset', cache / second['module'], observed], env)
        run_guest_load(guest, 0)
    finally:
        stop_daemon(daemon, daemon_log)

    # Direct migration API rejects truncated old/base/delta/config/key artifacts.
    direct_env = {k: v for k, v in env.items()
                  if k != 'LATC_DISABLE_PRETRANSLATE'} | {
        'LATC_AOT_V2_CONFIG_VERIFY': str(config_a),
        'LATC_AOT_THREADS': '1',
    }
    direct_old = work / 'direct-old.native'
    direct_module = work / 'direct-old.so'
    direct_result = run(
        [latc, 'compile-module', guest, '-o', direct_module,
         '--runner', runner, '--runtime-dir', runtime, '--tbset', union_path],
        direct_env | {'LATC_NATIVE_OUTPUT': str(direct_old)})
    direct_info = json.loads(direct_result.stdout)
    assert direct_info['tbs'] == len(union_keys), direct_info
    assert direct_info['source_sha256'] == source_sha, direct_info
    assert direct_old.is_file()
    old_inspect = json.loads(run([latc, 'inspect-native', '--json', direct_old],
                                 env).stdout)
    assert old_inspect['tbs'] == len(union_keys)

    base_native = work / 'migration-base.native'
    compile_keys = work / 'migration-compile.tbset'
    report = work / 'migration.report'
    prepared = run([latc, 'prepare-native-migration', direct_old, config_b,
                    union_path, '-o', base_native, '--compile-tbset', compile_keys,
                    '--report', report], env, check=False)
    assert prepared.returncode == 0, (prepared.stdout, prepared.stderr)
    assert 'mode=partial' in report.read_text(), report.read_text()
    compile_set = set(tb_key_set.read_key_set(compile_keys)[2])
    assert compile_set and compile_set < union_keys, (compile_set, union_keys)
    assert not compile_set & set(extra_keys), (compile_set, extra_keys)
    base_inspect = json.loads(run([latc, 'inspect-native', '--json',
                                   base_native], env).stdout)
    assert base_inspect['translation_config_sha256'] != \
        old_inspect['translation_config_sha256']
    assert base_inspect['tbs'] == len(union_keys) - len(compile_set)

    delta_env = {k: v for k, v in env.items()
                 if k != 'LATC_DISABLE_PRETRANSLATE'} | {
        'LATC_AOT_V2_CONFIG_VERIFY': str(config_b),
        'LATC_AOT_THREADS': '1',
    }
    delta_native = work / 'migration-delta.native'
    delta_module = work / 'migration-delta.so'
    run([latc, 'compile-module', guest, '-o', delta_module,
         '--runner', runner, '--runtime-dir', runtime,
         '--tbset', compile_keys],
        delta_env | {'LATC_NATIVE_OUTPUT': str(delta_native)})
    delta_inspect = json.loads(run([latc, 'inspect-native', '--json',
                                    delta_native], env).stdout)
    assert delta_inspect['translation_config_sha256'] == \
        base_inspect['translation_config_sha256']
    assert delta_inspect['tbs'] == len(compile_set)

    merged_native = work / 'migration-merged.native'
    merged = run([latc, 'merge-native-migrated', direct_old, config_b,
                  union_path, base_native, delta_native, '-o', merged_native], env,
                 check=False)
    assert merged.returncode == 0, (merged.stdout, merged.stderr)
    merged_inspect = json.loads(run([latc, 'inspect-native', '--json',
                                     merged_native], env).stdout)
    assert merged_inspect['tbs'] == len(union_keys)
    assert merged_inspect['translation_config_sha256'] == \
        base_inspect['translation_config_sha256']
    assert run([latc, 'audit-native-tu-execution', merged_native], env,
               check=False).returncode == 0

    # The compiler script must preserve JSON-only stdout while migrating.
    script_report = work / 'script-migration.report'
    script_module = work / 'script-migration.so'
    script_result = run(
        [latc, 'compile-module', guest, '-o', script_module,
         '--runner', runner, '--runtime-dir', runtime, '--tbset', union_path],
        delta_env | {
            'LATC_NATIVE_BASE': str(direct_old),
            'LATC_NATIVE_MIGRATE_CONFIG': '1',
            'LATC_PACK_OBSERVED_TBSET': str(union_path),
            'LATC_MIGRATION_REPORT': str(script_report),
        })
    script_info = json.loads(script_result.stdout)
    assert script_info['tbs'] == len(union_keys), script_info
    assert run([latc, 'validate-module-tbset', script_module, union_path],
               env, check=False).returncode == 0
    assert 'mode=partial' in script_report.read_text(), script_report.read_text()

    # With no retained TU, the script must fall back to a complete compile.
    cvt_only_tbset = work / 'cvt-only.tbset'
    run([sys.executable, tests / 'make-symbol-tbset.py', guest,
         'config_(cvt|extra_cvt)', cvt_only_tbset], env)
    cvt_only_keys = set(tb_key_set.read_key_set(cvt_only_tbset)[2])
    assert len(cvt_only_keys) == 2, cvt_only_keys
    cvt_old = work / 'cvt-only-old.native'
    cvt_module = work / 'cvt-only-old.so'
    cvt_result = run(
        [latc, 'compile-module', guest, '-o', cvt_module,
         '--runner', runner, '--runtime-dir', runtime,
         '--tbset', cvt_only_tbset],
        direct_env | {'LATC_NATIVE_OUTPUT': str(cvt_old)})
    assert json.loads(cvt_result.stdout)['tbs'] == len(cvt_only_keys)

    fallback_report = work / 'fallback.report'
    fallback_module = work / 'fallback.so'
    fallback_result = run(
        [latc, 'compile-module', guest, '-o', fallback_module,
         '--runner', runner, '--runtime-dir', runtime,
         '--tbset', cvt_only_tbset],
        delta_env | {
            'LATC_NATIVE_BASE': str(cvt_old),
            'LATC_NATIVE_MIGRATE_CONFIG': '1',
            'LATC_PACK_OBSERVED_TBSET': str(cvt_only_tbset),
            'LATC_MIGRATION_REPORT': str(fallback_report),
        })
    assert json.loads(fallback_result.stdout)['tbs'] == len(cvt_only_keys)
    assert run([latc, 'validate-module-tbset', fallback_module, cvt_only_tbset],
               env, check=False).returncode == 0
    fallback_text = fallback_report.read_text()
    assert 'mode=full' in fallback_text and \
        'fallback=no_retained_tbs' in fallback_text, fallback_text
    assert 'retained_keys=0' in fallback_text and \
        f'compile_keys={len(cvt_only_keys)}' in fallback_text, fallback_text

    def corrupt(source, target, cut=17):
        data = Path(source).read_bytes()
        Path(target).write_bytes(data[:cut])

    bad_old = work / 'bad-old.native'
    bad_config = work / 'bad.config'
    bad_required = work / 'bad-required.tbset'
    bad_base = work / 'bad-base.native'
    bad_delta = work / 'bad-delta.native'
    corrupt(direct_old, bad_old)
    corrupt(config_b, bad_config)
    corrupt(union_path, bad_required)
    corrupt(base_native, bad_base)
    corrupt(delta_native, bad_delta)
    rejections = [
        ([latc, 'prepare-native-migration', bad_old, config_b, union_path,
          '-o', work / 'reject-1', '--compile-tbset', work / 'reject-1.tbset'], work / 'reject-1'),
        ([latc, 'prepare-native-migration', direct_old, bad_config, union_path,
          '-o', work / 'reject-2', '--compile-tbset', work / 'reject-2.tbset'], work / 'reject-2'),
        ([latc, 'prepare-native-migration', direct_old, config_b, bad_required,
          '-o', work / 'reject-3', '--compile-tbset', work / 'reject-3.tbset'], work / 'reject-3'),
        ([latc, 'merge-native-migrated', direct_old, config_b, union_path,
          bad_base, delta_native, '-o', work / 'reject-4'], work / 'reject-4'),
        ([latc, 'merge-native-migrated', direct_old, config_b, union_path,
          base_native, bad_delta, '-o', work / 'reject-5'], work / 'reject-5'),
    ]
    for index, (command, output) in enumerate(rejections, 1):
        result = run(command, env, check=False)
        assert result.returncode != 0, (index, result.stdout, result.stderr)
        assert not output.exists(), (index, output)

    print('test-aot-v2-config-migration: PASS '
          f'keys={len(union_keys)} partial={retained}+{compiled_keys} '
          f'back={retained_back}+{compile_back} streaming={kept}+{rebuilt} '
          'fallback=1 reject=5 restart=1')


if __name__ == '__main__':
    main()
