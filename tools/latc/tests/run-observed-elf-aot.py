#!/usr/bin/env python3
"""Run an isolated ELF workload and compile its observed TB keys after exit."""

import argparse
import ctypes
import fcntl
import json
import os
from pathlib import Path
import shlex
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time


SCRIPT = str(Path(__file__).resolve())


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')


def compiler(latc, run, args):
    if args[0] in ('compile-module', 'emit-static-tbset', 'plan-source-tbset'):
        if (not (run / 'tree-exited').exists() or args[0] != 'compile-module'
                or '--tbset' not in args or '--static-tbset' in args
                or os.environ.get('LATC_TBSET_SELECTION') != 'exact'):
            raise RuntimeError('not an observed-key compile after guest exit')
        with open(args[1], 'rb') as source:
            if source.read(4) != b'\x7fELF':
                raise RuntimeError('observed ELF mode requires an ELF source')
        job = Path(tempfile.mkdtemp(prefix='job-', dir=run / 'compiler'))
        shutil.copyfile(args[args.index('--tbset') + 1], job / 'input.tbset')
        write_json(job / 'request.json', {'argv': [str(latc), *args],
                   'monotonic_ns': time.monotonic_ns(), 'env': {
                       k: os.environ[k] for k in ('LATC_TBSET_SELECTION', 'LATC_AOT_THREADS',
                           'LATC_TRUSTED_SOURCE_BLAKE3_256', 'LATC_NATIVE_BASE',
                           'LATC_NATIVE_BASE_MODULE', 'LATC_NATIVE_OUTPUT') if k in os.environ}})
    os.execv(latc, [str(latc), *args])


def terminate_children():
    children = Path(f'/proc/self/task/{os.getpid()}/children')
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        for child in children.read_text().split():
            try:
                os.kill(int(child), signal.SIGKILL)
            except ProcessLookupError:
                pass
        try:
            pid, _ = os.waitpid(-1, os.WNOHANG)
        except ChildProcessError:
            return
        if not pid:
            time.sleep(0.02)


def drain(run, timeout, command):
    # Wait for descendants even when they double-fork or change process group.
    libc = ctypes.CDLL(None, use_errno=True)
    if libc.prctl(36, 1, 0, 0, 0):  # PR_SET_CHILD_SUBREAPER
        raise OSError(ctypes.get_errno(), 'PR_SET_CHILD_SUBREAPER')
    with (run / 'guest.log').open('w') as log:
        guest = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + timeout
        while True:
            try:
                pid, status = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                break
            if pid == guest.pid:
                guest.returncode = os.waitstatus_to_exitcode(status)
                (run / 'guest.exit').write_text(f'{guest.returncode}\n')
            if time.monotonic() >= deadline:
                terminate_children()
                raise TimeoutError('guest process tree still running; refusing to flush')
            if not pid:
                time.sleep(0.02)
        if guest.returncode:
            raise subprocess.CalledProcessError(guest.returncode, command)


def current(cache):
    return {p.name: json.loads(p.read_text()) for p in sorted(cache.glob('*.current'))}


def tbset(path):
    data = path.read_bytes()
    magic, version, offset, digest, count, _ = struct.unpack_from('<8sII32sQQ', data)
    if (magic != b'LATTBKS\0' or version != 3 or offset != 64
            or len(data) != offset + count * 16):
        raise ValueError(f'invalid TBSET: {path}')
    return digest.hex(), data[offset:]


def capture_expected(latc, cache, run, old, env):
    accepted = run / 'accepted'
    accepted.mkdir()
    expected = run / 'expected'
    expected.mkdir()
    for source in sorted((cache / '.tbsets').glob('*.tbset')):
        known = accepted / source.name
        shutil.copyfile(source, known)
        base = old.get(source.stem + '.current')
        if base:
            subprocess.run([latc, 'missing-module-tbset', cache / base['module'], known,
                            '-o', expected / source.name], env=env, check=True)
        else:
            (expected / source.name).hardlink_to(known)


def audit(latc, cache, run, old, new, env):
    expected = dict(tbset(p) for p in (run / 'expected').glob('*.tbset'))
    seen = {}
    for job in sorted((run / 'compiler').glob('job-*')):
        digest, keys = tbset(job / 'input.tbset')
        settings = json.loads((job / 'request.json').read_text())['env']
        base = digest + '.current' in old
        if (digest in seen or not keys or keys != expected.get(digest)
                or base != ('LATC_NATIVE_BASE' in settings)
                or base != ('LATC_NATIVE_BASE_MODULE' in settings)):
            raise RuntimeError(f'compiler input does not match accepted delta: {job}')
        seen[digest] = len(keys) // 16
    if seen.keys() != {digest for digest, keys in expected.items() if keys}:
        raise RuntimeError('accepted deltas and compiler invocations differ')
    for digest in seen:
        module = cache / new[digest + '.current']['module']
        subprocess.run([latc, 'validate-module-tbset', module,
                        run / 'accepted' / (digest + '.tbset')], env=env, check=True)
    write_json(run / 'audit.json', {'compiler_input_keys': seen, 'sources': len(expected)})


def run(opts):
    prefix = opts.prefix.resolve()
    latc, latcd, runner = [prefix / 'bin' / n for n in ('latc', 'latcd', 'latx-x86_64')]
    work = opts.work.resolve()
    cache = work / 'cache'
    for path in (work, cache):
        path.mkdir(mode=0o700, exist_ok=True)
        if path.is_symlink() or path.stat().st_uid != os.getuid() or path.stat().st_mode & 0o077:
            raise RuntimeError(f'not a private directory: {path}')
    with (work / 'run.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run_round(opts, work, cache, latc, latcd, runner, prefix / 'lib')


def run_round(opts, work, cache, latc, latcd, runner, runtime):
    run = work / opts.round
    run.mkdir()
    scratch = run / 'scratch'
    scratch.mkdir()
    sock = run / 'latcd.sock'
    env = {k: v for k, v in os.environ.items() if not k.startswith(('LATC', 'LATX_'))}
    env.update(TMPDIR=str(scratch), LD_LIBRARY_PATH=str(runtime), LC_ALL='C',
               LATX_AOT='0', LATX_AOT_V2=str(int(not opts.jit)),
               LATX_AOT_V2_AUTOSTART='0', LATX_AOT_V2_REPORT='1',
               LATX_AOT_V2_CACHE_DIR=str(cache), LATX_AOT_V2_LATCD_SOCKET=str(sock),
               OBSERVED_AOT_RUNNER=str(runner))
    build = subprocess.check_output([latc, 'build-id'], env=env, text=True).strip()
    for binary, flag in ((latcd, '--build-id'), (runner, '--latc-build-id')):
        if subprocess.check_output([binary, flag], env=env, text=True).strip() != build:
            raise RuntimeError(f'build ID mismatch: {binary}')
    command = [str(runner) if arg == '@runner@' else arg for arg in opts.command]
    launch = [sys.executable, SCRIPT, '--drain', str(run), str(opts.timeout), *command]
    write_json(run / 'guest.json', {'argv': command, 'build_id': build, 'env': {
        k: v for k, v in env.items() if k.startswith('LATX_') or k in (
            'HOME', 'DISPLAY', 'XAUTHORITY', 'LD_LIBRARY_PATH', 'TMPDIR')}})
    if opts.jit:
        subprocess.run(launch, env=env, check=True)
        return

    old = current(cache)
    write_json(run / 'before.json', old)
    (run / 'compiler').mkdir()
    proxy = run / 'latc-proxy'
    proxy.write_text('#!/bin/sh\nexec ' + shlex.join([
        sys.executable, SCRIPT, '--compiler', str(latc), str(run)]) + ' "$@"\n')
    proxy.chmod(0o700)
    settings = dict(LATCD_SINGLE_GENERATION='0', LATC_TBSET_SELECTION='exact',
                    LATCD_COMPILE_TIMING='1', LATCD_COMPILE_TMPDIR=str(scratch))
    stats = run / 'stats.json'
    daemon_args = list(map(str, [latcd, '--serve', '--flush-only', '--workers', opts.workers,
                                '--socket', sock, '--cache-dir', cache, '--latc', proxy,
                                '--runner', runner, '--runtime-dir', runtime, '--stats', stats]))
    write_json(run / 'daemon.json', {'argv': daemon_args, 'env': settings})
    with (run / 'daemon.log').open('w') as log:
        daemon = subprocess.Popen(daemon_args, env={**env, **settings}, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + 20
            while not (sock.is_socket() and stats.is_file()):
                if daemon.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError('private daemon did not become ready')
                time.sleep(0.02)
            subprocess.run(launch, env=env, check=True)
            (run / 'tree-exited-at').write_text(f'{time.monotonic_ns()}\n')
            before = json.loads(stats.read_text())
            write_json(run / 'before-flush.json', before)
            if (any(before[k] for k in ('single_generation', 'compiled', 'failed',
                                       'running_sources', 'queue_full'))
                    or any((run / 'compiler').iterdir()) or current(cache) != old):
                raise RuntimeError('compiler, cache, or admission changed unexpectedly before flush')
            capture_expected(latc, cache, run, old, env)
            (run / 'tree-exited').write_text(f'{time.monotonic_ns()}\n')
            flush = ['/usr/bin/time', '-f', 'wall=%e user=%U sys=%S maxrss_kB=%M exit=%x',
                     '-o', str(run / 'flush.time'), str(latcd), '--flush-all', '--socket', str(sock)]
            write_json(run / 'flush.json', flush)
            with (run / 'flush.log').open('w') as out:
                subprocess.run(flush, env=env, stdout=out, stderr=subprocess.STDOUT,
                               timeout=2400, check=True)
            after = json.loads(stats.read_text())
            new = current(cache)
            write_json(run / 'after-flush.json', after)
            write_json(run / 'after.json', new)
            if any(after[k] for k in ('failed', 'queue_full', 'running_sources')):
                raise RuntimeError('daemon reported failed, rejected, or unfinished work')
            audit(latc, cache, run, old, new, env)
        finally:
            if daemon.poll() is None:
                daemon.send_signal(signal.SIGTERM)
                daemon.wait(timeout=30)


if __name__ == '__main__':
    if sys.argv[1:2] == ['--compiler']:
        compiler(Path(sys.argv[2]), Path(sys.argv[3]), sys.argv[4:])
    elif sys.argv[1:2] == ['--drain']:
        drain(Path(sys.argv[2]), int(sys.argv[3]), sys.argv[4:])
    else:
        parser = argparse.ArgumentParser(description=__doc__)
        parser.add_argument('--prefix', type=Path, required=True)
        parser.add_argument('--work', type=Path, required=True)
        parser.add_argument('--round', required=True)
        parser.add_argument('--jit', action='store_true')
        parser.add_argument('--workers', type=int, default=3)
        parser.add_argument('--timeout', type=int, default=150)
        parser.add_argument('command', nargs=argparse.REMAINDER)
        opts = parser.parse_args()
        if not opts.round or opts.round in ('.', '..', 'cache') or '/' in opts.round:
            parser.error('--round must be a unique directory name')
        if opts.command[:1] == ['--']:
            opts.command.pop(0)
        if not opts.command:
            parser.error('supply the workload command after --')
        os.umask(0o077)
        run(opts)
