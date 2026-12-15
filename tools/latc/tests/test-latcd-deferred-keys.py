#!/usr/bin/env python3
"""Exercise deferred ingestion in private multi-generation caches."""

import json
import os
from pathlib import Path
import re
import select
import shutil
import struct
import subprocess
import sys
import time


if len(sys.argv) not in (4, 5):
    raise SystemExit("usage: test-latcd-deferred-keys.py INSTALL_PREFIX X86_GUEST WORK [LIFETIME_GUEST]")
prefix, guest, work = (Path(arg).resolve() for arg in sys.argv[1:4])
lifetime_guest = Path(sys.argv[4]).resolve(strict=True) if len(sys.argv) == 5 else None
work.mkdir(mode=0o700)
guest = Path(shutil.copy2(guest, work / "guest-elf"))
latc, latcd, runner = (prefix / "bin" / name for name in ("latc", "latcd", "latx-x86_64"))
cache, sock, stats = (work / name for name in ("cache", "socket", "stats.json"))
config = work / "config"
env = {"PATH": "/usr/bin:/bin", "HOME": str(work), "TMPDIR": str(work),
       "LD_LIBRARY_PATH": str(prefix / "lib"), "LATCD_COMPILE_TMPDIR": str(work),
       "LATX_AOT": "0", "LATX_KZT": "0", "LATX_AOT_V2_AUTOSTART": "0",
       "LATCD_SINGLE_GENERATION": "0", "LATC_TBSET_SELECTION": "exact"}


def run(name, command, extra=None, expected=0):
    result = subprocess.run(command, env={**env, **(extra or {})},
                            capture_output=True, timeout=90)
    (work / (name + ".stdout")).write_bytes(result.stdout)
    (work / (name + ".stderr")).write_bytes(result.stderr)
    assert result.returncode == expected, (name, result.returncode, result.stderr)
    return result.stdout


def counters():
    return json.loads(stats.read_text())


def wait_until(predicate, timeout=10):
    deadline = time.monotonic() + timeout
    while not predicate():
        assert time.monotonic() < deadline
        time.sleep(0.05)


opts = {"LATX_AOT_V2": "1", "LATX_AOT_V2_CACHE_DIR": str(cache),
        "LATX_AOT_V2_REPORT": "1"}
jit = run("jit", [runner, guest], {"LATX_AOT_V2": "0"})
run("config", [runner, "--latc-translation-config-single",
               "--latc-translation-config-out", config, guest], {"LATX_AOT_V2": "1"})
command = [latcd, "--serve", "--flush-only", "--exact-pack-ranges", "--socket", sock,
           "--cache-dir", cache, "--stats", stats, "--latc", latc, "--runner", runner,
           "--runtime-dir", prefix / "lib"]
with (work / "daemon.log").open("w") as log:
    daemon = subprocess.Popen([*command, "--deferred-keys", config], env=env,
                              stdout=log, stderr=log)
    try:
        wait_until(lambda: sock.is_socket() and stats.is_file())
        assert run("cold", [runner, guest], opts) == jit
        stream, = (cache / ".journals").glob("*/keys")
        stream = stream.parent
        assert {p.name for p in stream.iterdir()} == {"registration", "keys"}
        registration = (stream / "registration").read_bytes()
        assert registration[:8] == b"LATJREG5"
        config_size, = struct.unpack_from("<I", registration, 160)
        assert registration[164:164 + config_size] == config.read_bytes()
        assert registration[164 + config_size:] == os.fsencode(guest)
        assert not list(cache.glob("*.current"))
        time.sleep(1.2)
        assert counters()["requests"] == counters()["compiled"] == 0
        run("wrong-mode", [runner, guest], {**opts, "LATX_AOT_V2_DEFERRED_KEYS": "0"},
            expected=125)
        flush = [latcd, "--flush-all", "--socket", sock]
        run("first-flush", flush)
        assert counters()["compiled"] == 1 and counters()["failed"] == 0, counters()
        manifest, = cache.glob("*.current")
        before = manifest.read_bytes()
        current = json.loads(before)
        keys, = (cache / ".tbsets").glob("*.tbset")
        run("coverage", [latc, "validate-module-tbset", cache / current["module"], keys])
        assert run("warm", [runner, guest], {**opts, "LATX_AOT_V2_DEFERRED_KEYS": "1"}) == jit
        assert re.search(r"aot_lookups=[1-9]\d*", (work / "warm.stderr").read_text())
        assert counters()["compiled"] == 1 and manifest.read_bytes() == before
        run("repeated-flush", flush)
        assert counters()["compiled"] == 1 and manifest.read_bytes() == before
    finally:
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=15)
run("wrong-daemon-mode", command, expected=1)

saved_guest = work / "saved-elf"
guest.rename(saved_guest)  # Keep the old receipt but make its original path unavailable.
assert (stream / "received.tbset").is_file()
with (work / "recovery.log").open("w") as log:
    stats.unlink()
    daemon = subprocess.Popen([*command, "--deferred-keys", config], env=env,
                              stdout=log, stderr=log)
    try:
        wait_until(lambda: sock.is_socket() and stats.is_file())
        changed = work / "changed-elf"
        good = work / "good-elf"
        for path in (changed, good):
            shutil.copy2(saved_guest, path)
            with path.open("ab") as output:
                output.write(path.name.encode())
            assert run("collect-" + path.name, [runner, path], opts) == jit
        with changed.open("ab") as output:
            output.write(b"updated on disk")
        run("recovered-flush", flush)
        assert (work / "recovery.log").read_text().count(
            "original ELF unavailable or changed") == 2
        assert counters()["compiled"] == 1 and counters()["failed"] == 0, counters()
        assert manifest.read_bytes() == before
        assert len(list(cache.glob("*.current"))) == 2
        assert run("recovered-warm", [runner, good], opts) == jit
        assert re.search(r"aot_lookups=[1-9]\d*", (work / "recovered-warm.stderr").read_text())
    finally:
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=15)
        saved_guest.rename(guest)

if lifetime_guest:
    lifetime_guest = Path(shutil.copy2(lifetime_guest, work / "hold-elf"))
    auto_cache, auto_sock, stats = (work / name for name in ("auto", "auto.sock", "auto.json"))
    auto_opts = {**opts, "LATX_AOT_V2_CACHE_DIR": str(auto_cache)}
    auto_daemon = [latcd, "--serve", "--flush-only", "--exact-pack-ranges",
                   "--auto-deferred-keys", "--socket", auto_sock, "--cache-dir", auto_cache,
                   "--stats", stats, "--latc", latc, "--runner", runner,
                   "--runtime-dir", prefix / "lib"]
    with (work / "auto.log").open("w") as log:
        daemon = subprocess.Popen(auto_daemon, env=env, stdout=log, stderr=log)
        try:
            wait_until(lambda: auto_sock.is_socket() and stats.is_file())
            assert not (auto_cache / ".deferred-config").exists()
            with (work / "producer.stderr").open("w") as errors:
                producer = subprocess.Popen([runner, lifetime_guest, "hold"],
                                            env={**env, **auto_opts},
                                            stdout=subprocess.PIPE, stderr=errors)
                try:
                    assert select.select([producer.stdout], [], [], 10)[0]
                    assert producer.stdout.readline() == b"SESSION_HOLD_READY\n"
                    assert run("auto-short-producer", [runner, guest], auto_opts) == jit
                    time.sleep(1.25)
                    assert producer.poll() is None
                    assert counters()["requests"] == counters()["compiled"] == 0
                    assert not list(auto_cache.glob("*.current"))
                    run("auto-busy-flush", [latcd, "--flush-all", "--socket", auto_sock],
                        expected=1)
                    assert counters()["requests"] == 0
                finally:
                    if producer.poll() is None:
                        producer.terminate()
                    producer.wait(timeout=10)
            wait_until(lambda: counters()["compiled"] == 2, timeout=60)
            assert counters()["failed"] == 0
            assert len(list(auto_cache.glob("*.current"))) == 2
            assert run("auto-warm", [runner, guest], auto_opts) == jit
            assert re.search(r"aot_lookups=[1-9]\d*", (work / "auto-warm.stderr").read_text())
        finally:
            if daemon.poll() is None:
                daemon.terminate()
            daemon.wait(timeout=15)

print("test-latcd-deferred-keys: PASS")
