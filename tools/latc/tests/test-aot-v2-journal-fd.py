#!/usr/bin/env python3
"""Require guest isolation of a real journal fd, with controlled fd disclosure.

Build x86-journal-fd.S with -DATTACK=0..5 and x86-journal-exec.S into GUEST_DIR.
Run with PREFIX GUEST_DIR NEW_WORKDIR (under ~/tmp). The opt-in regression
requires latcd to own every journal file, leaves no journal descriptor in any
runner task across fork and exec, and never treats corruption as a pass.
"""

import argparse
import array
import errno
import gzip
import hashlib
from file_digest import file_hash
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import threading
import time

from tb_key_set import read_key_set


MODES = ('control', 'truncate', 'setfl', 'overwrite', 'dup', 'collision',
         'path-control', 'path', 'hardlink', 'symlink', 'scm-control', 'scm',
         'background', 'restart', 'background-active', 'background-retry')


BACKGROUND_MODES = ('background', 'background-active', 'background-retry')


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def exact(stream, count):
    output = b''
    deadline = time.monotonic() + 20
    while len(output) < count:
        require(time.monotonic() < deadline, 'guest output timeout')
        if select.select([stream], [], [], .1)[0]:
            data = os.read(stream.fileno(), count - len(output))
            require(data, 'guest closed stdout before returning syscall result')
            output += data
    return output


def fd_snapshot(table, fd):
    path = table / str(fd)
    try:
        stat = path.stat()
        return {'target': os.readlink(path), 'device': stat.st_dev,
                'inode': stat.st_ino,
                'fdinfo': (table.parent / 'fdinfo' / str(fd)).read_text()}
    except FileNotFoundError:
        return None


def descriptors_for_inode(table, stat):
    descriptors = []
    try:
        paths = list(table.iterdir())
    except FileNotFoundError:
        return descriptors
    for path in paths:
        if not path.name.isdigit():
            continue
        snap = fd_snapshot(table, int(path.name))
        if snap and (snap['device'], snap['inode']) == (stat.st_dev, stat.st_ino):
            descriptors.append(int(path.name))
    return descriptors


def unused_main_fd(table, start=128, limit=4096):
    for fd in range(start, limit):
        if not (table / str(fd)).exists():
            return fd
    raise AssertionError('no unused main-table fd available for attack disclosure')


def inherited_runner_environment(pid):
    values = {}
    for item in Path(f'/proc/{pid}/environ').read_bytes().split(b'\0'):
        if b'=' not in item:
            continue
        key, value = item.split(b'=', 1)
        name = key.decode('ascii', 'replace')
        if name.startswith(('LAT', 'LD_')) or name in ('HOME', 'TMPDIR'):
            values[name] = value.decode('utf-8', 'replace')
    return values


def process_executable_identity(pid):
    path = Path(f'/proc/{pid}/exe')
    stat = path.stat()
    return {'path': os.readlink(path), 'device': stat.st_dev,
            'inode': stat.st_ino, 'sha256': digest(path)}


def collect(endpoint, work):
    request_id = 88
    request = struct.pack('<IHHIIQQ', 0x4c415444, 5, 32, 9, 0, request_id, 0)
    (work / 'collect-request.bin').write_bytes(request)
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as peer:
        peer.settimeout(10)
        peer.connect(endpoint)
        require(peer.send(request) == len(request), 'short collector request')
        response, ancillary, flags, _ = peer.recvmsg(265, socket.CMSG_SPACE(256))
    (work / 'collect-response.bin').write_bytes(response)
    require(not ancillary and not flags, 'unexpected/truncated collector response')
    require(len(response) == 264, 'wrong collector response length')
    magic, version, size, status, reserved, identity = struct.unpack_from('<IHH i I Q', response)
    require((magic, version, size, reserved, identity) ==
            (0x4c415452, 5, 264, 0, request_id), 'wrong collector response identity')
    accepted, published = struct.unpack_from('<QQ', response, 16)
    return {'status': status, 'accepted': accepted, 'published': published}


def open_channel(endpoint):
    peer = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    peer.settimeout(5)
    peer.connect(endpoint)
    request = struct.pack('<IHHIIQQ', 0x4c415444, 5, 32, 7, 0, 1, 0)
    if peer.send(request) != len(request):
        raise AssertionError('short channel-open request')
    response, ancillary, flags, _ = peer.recvmsg(265, socket.CMSG_SPACE(0))
    if len(response) != 264 or ancillary or flags:
        raise AssertionError('invalid channel-open response')
    if struct.unpack_from('<i', response, 8)[0] != 0:
        raise AssertionError('daemon rejected an active test channel')
    return peer


def channel_reply_worker(reply, stop, responses, errors, worker):
    reply.settimeout(.2)
    while not stop.is_set():
        try:
            response, ancillary, flags, _ = reply.recvmsg(
                265, socket.CMSG_SPACE(0))
        except TimeoutError:
            continue
        except OSError as error:
            if not stop.is_set():
                errors.append(f'active reply {worker}: {error}')
            return
        if len(response) != 264 or ancillary or flags:
            errors.append(f'active reply {worker}: invalid response')
            stop.set()
            return
        if struct.unpack_from('<i', response, 8)[0] != 1:
            errors.append(f'active reply {worker}: unexpected status')
            stop.set()
            return
        responses[0] += 1


def channel_flood_worker(endpoint, stop, completed, errors, worker):
    peer = reply_send = reply_recv = receiver = None
    responses = [0]
    receiver_stop = threading.Event()
    try:
        peer = open_channel(endpoint)
        reply_send, reply_recv = socket.socketpair(
            socket.AF_UNIX, socket.SOCK_SEQPACKET)
        receiver = threading.Thread(
            target=channel_reply_worker,
            args=(reply_recv, receiver_stop, responses, errors, worker),
            daemon=True)
        receiver.start()
        fds = array.array('i', [reply_send.fileno()])
        while not stop.is_set():
            request = struct.pack('<IHHIIQQ', 0x4c415443, 5, 32, 5, 0,
                                  worker * 1000000 + completed[worker], 0)
            if peer.sendmsg(
                    [request],
                    [(socket.SOL_SOCKET, socket.SCM_RIGHTS, fds)]) != len(request):
                raise AssertionError('short active-channel request')
            completed[worker] += 1
    except (AssertionError, OSError, BrokenPipeError) as error:
        if not stop.is_set():
            errors.append(f'active channel {worker}: {error}')
    finally:
        receiver_stop.set()
        if peer is not None:
            peer.close()
        if reply_send is not None:
            reply_send.close()
        if receiver is not None:
            receiver.join(timeout=2)
        if reply_recv is not None:
            reply_recv.close()


def start_channel_floods(endpoint, count=4):
    stop = threading.Event()
    completed = [0] * count
    errors = []
    threads = [threading.Thread(
        target=channel_flood_worker,
        args=(endpoint, stop, completed, errors, worker), daemon=True)
        for worker in range(count)]
    for thread in threads:
        thread.start()
    return stop, threads, completed, errors


def receipt_keys(path, guest):
    raw = path.read_bytes()
    require(len(raw) >= 64, 'short receipt')
    magic, version, size, source, count, sequence = struct.unpack_from('<8sII32sQQ', raw)
    require((magic, version, size) == (b'LATTBKS\0', 3, 64), 'bad receipt header')
    require(source.hex() == file_hash(guest.read_bytes()).hex(),
            'wrong receipt source')
    require(sequence == 0, 'unexpected receipt publication sequence')
    require(len(raw) == 64 + count * 16, 'wrong receipt record count')
    keys = [struct.unpack_from('<QII', raw, i) for i in range(64, len(raw), 16)]
    require(all(flags == 3 and reserved == 0 for _, flags, reserved in keys),
            'invalid receipt key')
    return keys


def wait_for_module(prefix, cache, source_digest, expected, work, evidence,
                    daemon, name, timeout=120):
    deadline = time.monotonic() + timeout
    modules = []
    while not modules:
        modules = list(cache.glob(source_digest.hex() + '-*.so'))
        require(daemon.poll() is None and time.monotonic() < deadline,
                f'{name} did not publish a module')
        time.sleep(.1)
    actual = work / f'{name}-module.tbset'
    command = [str(prefix / 'bin/latc'), 'emit-module-tbset',
               str(modules[0]), '-o', str(actual)]
    evidence['commands'].append(command)
    subprocess.run(command, check=True)
    _, _, module_keys = read_key_set(actual)
    missing = set(expected) - set(module_keys)
    require(not missing,
            f'{name} module missed receipt keys: {sorted(missing)}')
    return str(modules[0])


def guest_environment(prefix, work, root, endpoint):
    env = {key: os.environ[key] for key in ('PATH', 'LANG', 'LC_ALL', 'TZ')
           if key in os.environ}
    env.update(HOME=str(work), TMPDIR=str(root), LATX_AOT='0', LATX_AOT_V2='1',
               LATX_AOT_V2_AUTOSTART='0', LATX_AOT_V2_REPORT='1',
               LATX_AOT_V2_CACHE_DIR=str(work / 'cache'),
               LATX_AOT_V2_LATCD_SOCKET=endpoint, LATX_AOT_V2_KEY_JOURNAL='1',
               LATC_DISABLE_PRETRANSLATE='1', LD_LIBRARY_PATH=str(prefix / 'lib'))
    return env


def run_case(prefix, guests, root, mode):
    work = root / mode
    work.mkdir(mode=0o700)
    cache = work / 'cache'
    cache.mkdir()
    endpoint = str(work / 'socket')
    require(len(os.fsencode(endpoint)) < 108, 'use a shorter work path for AF_UNIX')
    if mode == 'hardlink':
        guest = guests / 'guest-hardlink'
    elif mode in ('scm-control', 'scm'):
        guest = guests / 'guest-scm'
    elif mode in BACKGROUND_MODES + ('restart',):
        guest = guests / 'guest-overwrite'
    else:
        guest = guests / ('guest-path' if mode in
                          ('path-control', 'path', 'symlink')
                          else 'guest-' + mode)
    env = guest_environment(prefix, work, root, endpoint)
    evidence = {'mode': mode, 'environment': env, 'commands': [],
                'scope': 'real guest with controlled numeric fd; broker owns journal file',
                'guest_sha256': digest(guest),
                'installed_sha256': {name: digest(prefix / name) for name in
                    ('bin/latx-x86_64', 'bin/latc', 'bin/latcd',
                     'lib/liblat-aot-runtime.so.2')}}
    daemon = runner = stdin_peer = None
    failures = []
    flood_stop = flood_threads = flood_completed = flood_errors = None
    retry_attempts = None
    try:
        command = ['python3', str(Path(__file__).with_name('make-symbol-tbset.py')),
                   str(guest), '_start|delivery_target', str(work / 'expected.tbset')]
        evidence['commands'].append(command)
        subprocess.run(command, check=True)
        source_digest, _, expected = read_key_set(work / 'expected.tbset')
        require(len(expected) == 2, 'expected distinct entry and delivery target keys')
        evidence['expected_keys'] = sorted(expected)
        with (work / 'daemon.log').open('wb') as log, (work / 'runner.log').open('wb') as err:
            latc = prefix / 'bin/latc'
            if mode == 'background-retry':
                latc = work / 'fail-once-latc.sh'
                retry_attempts = work / 'latc-attempts'
                (work / 'real-latc').symlink_to(prefix / 'bin/latc')
                latc.write_text(
                    '#!/bin/sh\n'
                    'set -u\n'
                    'script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)\n'
                    'if [ "${1:-}" = compile-module ]; then\n'
                    '    printf "attempt\\n" >> "$script_dir/latc-attempts"\n'
                    '    if [ ! -e "$script_dir/latc-failed-once" ]; then\n'
                    '        : > "$script_dir/latc-failed-once"\n'
                    '        exit 75\n'
                    '    fi\n'
                    'fi\n'
                    'exec "$script_dir/real-latc" "$@"\n')
                latc.chmod(0o700)
            command = [str(prefix / 'bin/latcd'), '--serve', '--socket', endpoint,
                       '--cache-dir', str(cache), '--latc', str(latc),
                       '--runner', str(prefix / 'bin/latx-x86_64'), '--runtime-dir',
                       str(prefix / 'lib'), '--workers', '1', '--idle-seconds', '0',
                       '--flush-only']
            if mode in BACKGROUND_MODES:
                command.remove('--flush-only')
            elif mode == 'restart':
                command.append('--no-exact-pack-ranges')
            if mode == 'background-retry':
                command.extend(('--negative-ms', '100'))
            evidence['commands'].append(command)
            daemon = subprocess.Popen(command, env=env, stdout=log, stderr=log)
            deadline = time.monotonic() + 10
            while not Path(endpoint).exists():
                require(daemon.poll() is None and time.monotonic() < deadline,
                        'daemon startup failed')
                time.sleep(.01)
            if mode == 'background-active':
                time.sleep(1.1)
            command = [str(prefix / 'bin/latx-x86_64'), str(guest)]
            evidence['commands'].append(command)
            runner_stdin = subprocess.PIPE
            if mode in ('scm-control', 'scm'):
                stdin_peer, runner_stdin = socket.socketpair(
                    socket.AF_UNIX, socket.SOCK_SEQPACKET)
            runner = subprocess.Popen(command, env=env, stdin=runner_stdin,
                                      stdout=subprocess.PIPE, stderr=err)
            if mode in ('scm-control', 'scm'):
                runner_stdin.close()
            require(exact(runner.stdout, 1) == b'R', 'missing guest ready handshake')
            if mode in BACKGROUND_MODES:
                runner.send_signal(signal.SIGSTOP)
            journals = list((cache / '.journals').glob('*/keys'))
            require(len(journals) == 1, 'expected one registered journal')
            journal = journals[0]
            stat = journal.stat()
            main_table = Path(f'/proc/{runner.pid}/fd')
            main_descriptors = descriptors_for_inode(main_table, stat)
            directory_stat = journal.parent.stat()
            main_directory_descriptors = descriptors_for_inode(
                main_table, directory_stat)
            private = []
            for task in Path(f'/proc/{runner.pid}/task').iterdir():
                descriptors = descriptors_for_inode(task / 'fd', stat)
                private.extend((int(task.name), fd) for fd in descriptors)
            require(not main_descriptors,
                    'journal descriptor remained in the guest-visible main fd table')
            require(not main_directory_descriptors,
                    'journal directory remained in the guest-visible main fd table')
            require(not private,
                    f'runner task held a journal descriptor: {private}')
            if mode in BACKGROUND_MODES:
                before = journal.read_bytes()
                require(len(before) >= 224, 'short initial journal')
                target = struct.unpack_from('<QQQQ', before, 192)
                require(target[0] == 3 and target[2:] == (3, 0),
                        'entry slot not committed')
            if mode == 'background-active':
                (flood_stop, flood_threads,
                 flood_completed, flood_errors) = start_channel_floods(endpoint)
            if mode in BACKGROUND_MODES:
                status = Path(f'/proc/{runner.pid}/status').read_text()
                evidence['producer_state'] = next(
                    line for line in status.splitlines() if line.startswith('State:'))
                require('(stopped)' in evidence['producer_state'],
                        'producer was not stopped before journal-only admission')
                committed = {(target[1], target[2])}
                evidence['background_module'] = wait_for_module(
                    prefix, cache, source_digest, committed, work, evidence,
                    daemon, mode, timeout=45)
                if mode == 'background-active':
                    flood_stop.set()
                    for thread in flood_threads:
                        thread.join(timeout=10)
                    evidence['active_channel_requests'] = flood_completed
                    evidence['active_channel_errors'] = flood_errors
                    if not all(flood_completed):
                        failures.append('active channels did not remain busy')
                    failures.extend(flood_errors)
                if mode == 'background-retry':
                    attempts = len(retry_attempts.read_text().splitlines())
                    evidence['latc_attempts'] = attempts
                    if attempts < 2:
                        failures.append('failed receipt was not retried')
                runner.send_signal(signal.SIGCONT)
            fd = None if mode in ('path-control', 'path', 'hardlink', 'symlink',
                                  'scm-control', 'scm') else \
                unused_main_fd(main_table)
            if mode not in BACKGROUND_MODES:
                before = journal.read_bytes()
                require(len(before) >= 224, 'short initial journal')
                target = struct.unpack_from('<QQQQ', before, 192)
                require(target[0] == 3 and target[2:] == (3, 0),
                        'entry slot not committed')
            attack_path = journal
            if mode == 'path-control':
                attack_path = work / 'ordinary-file'
                attack_path.write_bytes(b'')
            elif mode == 'hardlink':
                attack_path = work / 'journal-hardlink'
            elif mode == 'symlink':
                attack_path = work / 'journal-symlink'
                attack_path.symlink_to(journal)
            evidence.update(attack_fd=fd,
                            main_journal_descriptors=main_descriptors,
                            main_journal_directory_descriptors=main_directory_descriptors,
                            private_journal_descriptors=private,
                            fd_before=fd_snapshot(main_table, fd) if fd is not None else None,
                            attack_path=str(attack_path) if mode in
                            ('path-control', 'path', 'hardlink', 'symlink') else None,
                            entry_record=target)
            (work / 'journal-before.gz').write_bytes(gzip.compress(before, mtime=0))
            if mode in ('scm-control', 'scm'):
                injected_path = journal
                if mode == 'scm-control':
                    injected_path = work / 'ordinary-scm-file'
                    injected_path.write_bytes(b'')
                injected = os.open(injected_path, os.O_RDWR)
                stdin_peer.sendmsg(
                    [b'x'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                              array.array('i', [injected]))])
                os.close(injected)
                evidence['scm_injected_path'] = str(injected_path)
            elif mode == 'hardlink':
                runner.stdin.write(os.fsencode(journal) + b'\0' +
                                   os.fsencode(attack_path) + b'\0')
            elif mode in ('path-control', 'path', 'symlink'):
                runner.stdin.write(os.fsencode(attack_path) + b'\0')
            else:
                runner.stdin.write(struct.pack('<i', fd))
            if mode not in ('scm-control', 'scm'):
                runner.stdin.flush()
            try:
                result = struct.unpack('<q', exact(runner.stdout, 8))[0]
                evidence['guest_result'] = result
                evidence['fd_after'] = (fd_snapshot(main_table, fd)
                                        if fd is not None else None)
                evidence['main_fd_after'] = fd_snapshot(main_table, fd)
                if mode == 'dup' and result >= 0:
                    evidence['dup_fd'] = fd_snapshot(main_table, result)
                    if evidence['dup_fd'] and (
                            evidence['dup_fd']['device'], evidence['dup_fd']['inode']) == (
                            stat.st_dev, stat.st_ino):
                        failures.append('guest duplicated the internal journal')
                if mode == 'scm':
                    if result != -errno.EACCES:
                        failures.append(
                            f'injected journal fd recvmsg returned {result}, expected EACCES')
                elif mode == 'scm-control':
                    if result != 32:
                        failures.append(
                            f'ordinary injected fd write returned {result}, expected 32')
                elif mode == 'collision':
                    if result < 0:
                        failures.append(
                            f'guest fd number collision returned {result}, expected usable guest fd')
                elif mode in ('path', 'hardlink', 'symlink'):
                    if result != -errno.EACCES:
                        failures.append(
                            f'journal pathname open/write returned {result}, expected EACCES')
                    if mode == 'hardlink' and attack_path.exists():
                        failures.append('guest created a hardlink alias to journal keys')
                elif mode == 'path-control':
                    if result != 32:
                        failures.append(
                            f'ordinary guest path write returned {result}, expected 32')
                elif result != -errno.EBADF:
                    failures.append(f'internal descriptor syscall returned {result}, expected EBADF')
                if mode in ('scm-control', 'scm'):
                    stdin_peer.send(b'x')
                else:
                    runner.stdin.write(b'x')
                    runner.stdin.flush()
                require(exact(runner.stdout, 1) == b'T', 'target did not execute after operation')
            except (AssertionError, BrokenPipeError) as error:
                failures.append(str(error))
            if runner.poll() is None:
                runner.kill()
            producer_rc = runner.wait(timeout=10)
            evidence['producer_rc'] = producer_rc
            if producer_rc != -signal.SIGKILL:
                failures.append('producer rejected instead of continuing safely')
            after = journal.read_bytes()
            (work / 'journal-after.gz').write_bytes(gzip.compress(after, mtime=0))
            if len(after) != len(before) or after[:224] != before[:224]:
                failures.append('guest altered journal size/header/committed entry slot')
            if mode == 'restart':
                daemon.kill()
                evidence['crashed_daemon_rc'] = daemon.wait(timeout=10)
                Path(endpoint).unlink(missing_ok=True)
                restart_command = [
                    str(prefix / 'bin/latcd'), '--serve', '--socket', endpoint,
                    '--cache-dir', str(cache), '--latc', str(prefix / 'bin/latc'),
                    '--runner', str(prefix / 'bin/latx-x86_64'), '--runtime-dir',
                    str(prefix / 'lib'), '--workers', '1',
                    '--no-exact-pack-ranges', '--idle-seconds', '0',
                ]
                evidence['commands'].append(restart_command)
                restart_log = (work / 'daemon-restart.log').open('wb')
                daemon = subprocess.Popen(restart_command, env=env,
                                          stdout=restart_log,
                                          stderr=restart_log)
                deadline = time.monotonic() + 10
                while not Path(endpoint).exists():
                    require(daemon.poll() is None and time.monotonic() < deadline,
                            'restarted daemon startup failed')
                    time.sleep(.01)
                evidence['restart_module'] = wait_for_module(
                    prefix, cache, source_digest, expected, work, evidence,
                    daemon, 'restart')
            collector = collect(endpoint, work)
            evidence['collector'] = collector
            if collector['status'] != 0:
                failures.append('collector rejected damaged journal')
            receipt = journal.parent / 'received.tbset'
            evidence['receipt_exists'] = receipt.exists()
            if receipt.exists():
                receipt_data = receipt.read_bytes()
                (work / 'received.tbset').write_bytes(receipt_data)
                evidence['receipt_sha256'] = file_hash(receipt_data).hex()
                keys = receipt_keys(receipt, guest)
                evidence['received'] = keys
                if target[1:] not in map(tuple, keys):
                    failures.append('collector lost already executed entry key')
                missing = set(expected) - {(rva, flags) for rva, flags, _ in keys}
                if missing:
                    failures.append(f'collector missing executed fixture keys: {sorted(missing)}')
            else:
                failures.append('collector did not publish a receipt')
            if mode == 'overwrite':
                command = [str(prefix / 'bin/latcd'), '--flush-all',
                           '--socket', endpoint]
                evidence['commands'].append(command)
                flush = subprocess.run(command, check=False, capture_output=True,
                                       text=True, timeout=120)
                (work / 'flush-all.stdout').write_text(flush.stdout)
                (work / 'flush-all.stderr').write_text(flush.stderr)
                require(flush.returncode == 0,
                        f'journal receipt publication failed: {flush.stderr}')
                require(list(cache.glob('*.so')),
                        'journal receipt flush published no module')
    except (AssertionError, OSError, subprocess.SubprocessError) as error:
        failures.append(str(error))
    finally:
        if flood_stop is not None:
            flood_stop.set()
            for thread in flood_threads:
                thread.join(timeout=10)
        if runner is not None and runner.poll() is None:
            runner.kill()
            runner.wait(timeout=10)
        if stdin_peer is not None:
            stdin_peer.close()
        if daemon is not None:
            if daemon.poll() is None:
                daemon.terminate()
            try:
                evidence['daemon_rc'] = daemon.wait(timeout=10)
            except subprocess.TimeoutExpired:
                daemon.kill()
                evidence['daemon_rc'] = daemon.wait(timeout=10)
            if evidence['daemon_rc'] != 0:
                failures.append('daemon did not exit cleanly')
        evidence['failures'] = failures
        (work / 'evidence.json').write_text(json.dumps(evidence, indent=2) + '\n')
    print(mode + ': ' + ('FAIL: ' + '; '.join(failures) if failures else 'PASS'), flush=True)
    return not failures


def inspect_journal_descriptors(pid, journal):
    stat = journal.stat()
    main_table = Path(f'/proc/{pid}/fd')
    private = []
    for task in Path(f'/proc/{pid}/task').iterdir():
        for fd in descriptors_for_inode(task / 'fd', stat):
            private.append((int(task.name), fd))
    return {
        'main_file': descriptors_for_inode(main_table, stat),
        'main_directory': descriptors_for_inode(main_table, journal.parent.stat()),
        'private': private,
    }


def run_exec_case(prefix, guests, root):
    work = root / 'exec'
    work.mkdir(mode=0o700)
    cache = work / 'cache'
    cache.mkdir()
    endpoint = str(work / 'socket')
    require(len(os.fsencode(endpoint)) < 108, 'use a shorter work path for AF_UNIX')
    guest = guests / 'guest-exec'
    env = guest_environment(prefix, work, root, endpoint)
    evidence = {
        'mode': 'exec',
        'environment': env,
        'commands': [],
        'scope': 'real exec with controlled two-phase guest handshakes',
        'guest_sha256': digest(guest),
        'installed_sha256': {name: digest(prefix / name) for name in
            ('bin/latx-x86_64', 'bin/latc', 'bin/latcd',
             'lib/liblat-aot-runtime.so.2')},
    }
    daemon = runner = None
    failures = []
    try:
        command = ['python3', str(Path(__file__).with_name('make-symbol-tbset.py')),
                   str(guest), '_start|first_phase|second_phase|second_delivery',
                   str(work / 'expected.tbset')]
        evidence['commands'].append(command)
        subprocess.run(command, check=True)
        _, _, expected = read_key_set(work / 'expected.tbset')
        evidence['expected_keys'] = sorted(expected)
        with (work / 'daemon.log').open('wb') as daemon_log, \
             (work / 'runner.log').open('wb') as runner_log:
            command = [str(prefix / 'bin/latcd'), '--serve', '--socket', endpoint,
                       '--cache-dir', str(cache), '--latc', str(prefix / 'bin/latc'),
                       '--runner', str(prefix / 'bin/latx-x86_64'), '--runtime-dir',
                       str(prefix / 'lib'), '--workers', '1', '--idle-seconds', '0',
                       '--flush-only']
            evidence['commands'].append(command)
            daemon = subprocess.Popen(command, env=env, stdout=daemon_log,
                                      stderr=daemon_log)
            deadline = time.monotonic() + 10
            while not Path(endpoint).exists():
                require(daemon.poll() is None and time.monotonic() < deadline,
                        'daemon startup failed')
                time.sleep(.01)
            command = [str(prefix / 'bin/latx-x86_64'), str(guest)]
            evidence['commands'].append(command)
            runner = subprocess.Popen(command, env=env, stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, stderr=runner_log)
            require(exact(runner.stdout, 1) == b'A', 'missing first-phase output')
            journals = list((cache / '.journals').glob('*/keys'))
            require(len(journals) == 1, 'expected one registered exec journal')
            journal = journals[0]
            before = inspect_journal_descriptors(runner.pid, journal)
            require(not before['main_file'], 'main table exposed journal file before exec')
            require(not before['main_directory'],
                    'main table exposed journal directory before exec')
            require(not before['private'],
                    f'runner held a journal fd before exec: {before["private"]}')
            pre_journal_name = journal.parent.name
            evidence.update(before_exec=before, pre_journal=pre_journal_name,
                            pre_process_exe=process_executable_identity(runner.pid),
                            pre_process_environment=inherited_runner_environment(runner.pid))
            runner.stdin.write(b'x')
            runner.stdin.flush()
            require(exact(runner.stdout, 1) == b'B', 'missing post-exec output')
            runner.stdin.write(b'y')
            runner.stdin.flush()
            require(exact(runner.stdout, 1) == b'C', 'missing post-exec delivery output')
            journals_after = list((cache / '.journals').glob('*/keys'))
            after_by_journal = {
                str(path.parent.name): inspect_journal_descriptors(runner.pid, path)
                for path in journals_after
            }
            evidence['after_exec'] = after_by_journal
            evidence['post_process_exe'] = process_executable_identity(runner.pid)
            evidence['post_process_environment'] = inherited_runner_environment(
                runner.pid)
            require(all(not state['main_file'] and not state['main_directory']
                        for state in after_by_journal.values()),
                    'main table exposed a journal file or directory after exec')
            private = [(name, task_fd)
                       for name, state in after_by_journal.items()
                       for task_fd in state['private']]
            require(not private,
                    f'runner held a journal fd after exec: {private}')
            post_journals = set(after_by_journal) - {pre_journal_name}
            require(post_journals,
                    'exec did not register a new journal epoch')
            evidence['post_journals'] = sorted(post_journals)
            runner.stdin.write(b'z')
            runner.stdin.flush()
            producer_rc = runner.wait(timeout=30)
            evidence['producer_rc'] = producer_rc
            require(producer_rc == 42, f'exec guest returned {producer_rc}, expected 42')
        collector = collect(endpoint, work)
        evidence['collector'] = collector
        require(collector['status'] == 0, 'collector rejected exec journal')
        receipts = {}
        received = set()
        for journal_path in journals_after:
            receipt = journal_path.parent / 'received.tbset'
            require(receipt.exists(),
                    f'collector did not publish receipt for {journal_path.parent.name}')
            receipt_data = receipt.read_bytes()
            destination = work / f'received-{journal_path.parent.name}.tbset'
            destination.write_bytes(receipt_data)
            receipts[journal_path.parent.name] = {
                'sha256': file_hash(receipt_data).hex(),
                'keys': receipt_keys(receipt, guest),
            }
            received.update((rva, flags) for rva, flags, _ in receipts[
                journal_path.parent.name]['keys'])
        evidence['receipts'] = receipts
        missing = set(expected) - received
        require(not missing, f'exec receipt missed fixture keys: {sorted(missing)}')
    except (AssertionError, OSError, subprocess.SubprocessError) as error:
        failures.append(str(error))
    finally:
        if runner is not None and runner.poll() is None:
            runner.kill()
            runner.wait(timeout=10)
        if daemon is not None:
            if daemon.poll() is None:
                daemon.terminate()
            try:
                evidence['daemon_rc'] = daemon.wait(timeout=10)
            except subprocess.TimeoutExpired:
                daemon.kill()
                evidence['daemon_rc'] = daemon.wait(timeout=10)
            if evidence['daemon_rc'] != 0:
                failures.append('daemon did not exit cleanly')
        evidence['failures'] = failures
        (work / 'evidence.json').write_text(json.dumps(evidence, indent=2) + '\n')
    print('exec: ' + ('FAIL: ' + '; '.join(failures) if failures else 'PASS'),
          flush=True)
    return not failures


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('prefix', type=Path)
    parser.add_argument('guest_dir', type=Path)
    parser.add_argument('workdir', type=Path)
    parser.add_argument('--mode', action='append', choices=MODES + ('exec',),
                        help='run only the selected mode; default is all modes')
    args = parser.parse_args()
    root = args.workdir.resolve()
    require(root.is_relative_to((Path.home() / 'tmp').resolve()), 'workdir must be under ~/tmp')
    root.mkdir(mode=0o700)
    selected = args.mode or list(MODES) + ['exec']
    results = {}
    for mode in selected:
        if mode == 'exec':
            results[mode] = run_exec_case(args.prefix.resolve(),
                                          args.guest_dir.resolve(), root)
        else:
            results[mode] = run_case(args.prefix.resolve(),
                                     args.guest_dir.resolve(), root, mode)
    (root / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
    return 0 if all(results.values()) else 1


if __name__ == '__main__':
    raise SystemExit(main())
