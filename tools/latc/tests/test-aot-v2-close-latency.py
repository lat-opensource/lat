#!/usr/bin/env python3
"""Unrelated guest closes must not wait for a stalled TB submission."""
import array
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import threading
import time

# Match the local latcd-protocol.h request and response layouts.
REQUEST = struct.Struct('<IHHIIQQ')
RESPONSE = struct.Struct('<IHHiIQQQ32s192s')
REQUEST_MAGIC = 0x4c415444
RESPONSE_MAGIC = 0x4c415452
SUBMIT_OPS = (1, 15)
LIFECYCLE_OPS = (5, 7, 12, 13, 14)

runner, runtime, rootfs, work = sys.argv[1:]
work = Path(work)
work.mkdir(parents=True, exist_ok=True)
build_id = subprocess.check_output(
    [runner, '--latc-build-id'],
    env={**os.environ, 'LD_LIBRARY_PATH': runtime}, text=True).strip()

guest = '''import os,sys,threading,time
marker,ready,mode=sys.argv[1:]
fd=os.open('/dev/null',os.O_RDONLY)
started=threading.Event()
trigger=threading.Event()
source=None
def close_source():
    trigger.wait()
    targets=[]
    for name in os.listdir('/proc/self/fd'):
        try:
            if int(name)>=3 and os.readlink('/proc/self/fd/'+name)==source:
                targets.append(int(name))
        except OSError: pass
    assert targets, 'no matching source descriptors'
    started.set()
    for src in targets:
        os.close(src)
if mode=='source-close':
    worker=threading.Thread(target=close_source,daemon=True)
    worker.start()
open(ready,'w').close()
deadline=time.monotonic()+20
while not os.path.isfile(marker):
    assert time.monotonic()<deadline, 'no stalled submission'
    import hashlib, decimal, random, fractions
    assert sum(range(1000))==499500
    time.sleep(.02)
source=open(marker).read().strip()
print('source='+source,flush=True)
if mode=='source-close':
    trigger.set()
    assert started.wait(5)
    time.sleep(.3)
    assert worker.is_alive(), 'source close did not overlap stalled submission'
t=time.monotonic()
os.close(fd)
print('elapsed='+str(time.monotonic()-t),flush=True)
os._exit(0)
'''


def check_close(mode):
    path = work / (mode + '.sock')
    marker = work / (mode + '.source')
    ready = work / (mode + '.ready')
    server = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    server.bind(str(path))
    server.listen(128)
    server.settimeout(.1)
    stop = threading.Event()
    release = threading.Event()
    stalled = threading.Event()
    lock = threading.Lock()
    records, errors, handlers = [], [], []

    def handle(client):
        client.settimeout(.2)
        try:
            while not stop.is_set():
                try:
                    payload, ancillary, flags, _ = client.recvmsg(
                        REQUEST.size, socket.CMSG_SPACE(4 * 8))
                except socket.timeout:
                    continue
                if not payload:
                    return
                fds = []
                try:
                    for level, kind, data in ancillary:
                        if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                            descriptors = array.array('i')
                            descriptors.frombytes(data)
                            fds.extend(descriptors)
                    assert not flags & (socket.MSG_TRUNC | socket.MSG_CTRUNC)
                    magic, version, size, op, _, rid, seq = REQUEST.unpack(payload)
                    assert magic == REQUEST_MAGIC and size == REQUEST.size
                    assert op in SUBMIT_OPS + LIFECYCLE_OPS
                    records.append(dict(op=op, fds=len(fds), version=version))
                    if op in SUBMIT_OPS:
                        assert len(fds) == 3, records
                        if ready.exists() and not release.is_set():
                            target = os.readlink('/proc/self/fd/' + str(fds[0]))
                            assert target.startswith(rootfs + '/'), target
                            with lock:
                                if not stalled.is_set():
                                    temporary = marker.with_suffix('.tmp')
                                    temporary.write_text(target)
                                    temporary.rename(marker)
                                    stalled.set()
                            assert release.wait(30), 'TB submission was never released'
                    else:
                        assert not fds, records
                    client.sendall(RESPONSE.pack(
                        RESPONSE_MAGIC, version, RESPONSE.size, 0, 0,
                        rid, seq, 0, bytes(32), build_id.encode()))
                finally:
                    for fd in fds:
                        os.close(fd)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as exc:
            errors.append(repr(exc))
        finally:
            client.close()

    def listen():
        while not stop.is_set():
            try:
                client, _ = server.accept()
            except socket.timeout:
                continue
            handler = threading.Thread(target=handle, args=(client,))
            handlers.append(handler)
            handler.start()

    listener = threading.Thread(target=listen)
    listener.start()
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('LATC_', 'LATX_', 'LAT_LD_'))}
    env.update(LD_LIBRARY_PATH=runtime, LAT_LD_PREFIX=rootfs,
               LATX_AOT='0', LATX_AOT_V2='1', LATX_AOT_V2_AUTOSTART='0',
               LATX_AOT_V2_LATCD_SOCKET=str(path),
               LATX_AOT_V2_SUBMIT_TIMEOUT_MS='15000',
               LATX_AOT_V2_DEFERRED_KEYS='0', LATX_AOT_V2_REPORT='1')
    command = [runner, '-L', rootfs, rootfs + '/usr/bin/python3',
               '-S', '-c', guest, str(marker), str(ready), mode]
    process = None
    data = b''
    seen = False
    was_stalled = False
    try:
        with (work / (mode + '.stderr')).open('wb') as err:
            process = subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                                       stderr=err)
            deadline = time.monotonic() + 35
            # The guest's exit can wait for submission. Measure its close
            # before releasing the daemon, then let it exit normally.
            while time.monotonic() < deadline:
                if select.select([process.stdout], [], [], .1)[0]:
                    part = os.read(process.stdout.fileno(), 4096)
                    if not part:
                        break
                    data += part
                    if b'elapsed=' in data and data.endswith(b'\n'):
                        seen = True
                        break
                if process.poll() is not None:
                    break
                if b'source=' in data:
                    deadline = min(deadline, time.monotonic() + 3)
            was_stalled = stalled.is_set() and not release.is_set()
            release.set()
            remainder, _ = process.communicate(timeout=60)
            data += remainder
    finally:
        release.set()
        if process is not None:
            if process.poll() is None:
                process.kill()
                remainder, _ = process.communicate()
                data += remainder
            process.stdout.close()
        stop.set()
        listener.join()
        server.close()
        for handler in handlers:
            handler.join()
        path.unlink()
        output = data.decode(errors='replace')
        (work / (mode + '.json')).write_text(json.dumps(dict(
            command=command, returncode=process.returncode if process else None,
            stdout=output, stalled=was_stalled, elapsed_seen_before_release=seen,
            requests=records, errors=errors), indent=2))
    assert not errors, errors
    assert was_stalled and seen, 'close did not complete during real stalled submission'
    assert process.returncode == 0, (work / (mode + '.stderr')).read_text()
    elapsed = float(output.split('elapsed=')[1].splitlines()[0])
    assert elapsed < 1, f'{mode}: close blocked for {elapsed:.3f}s'
    print(f'{mode}: close={elapsed:.6f}s', flush=True)


for mode in ('ordinary', 'source-close'):
    check_close(mode)
print('test-aot-v2-close-latency: PASS')
