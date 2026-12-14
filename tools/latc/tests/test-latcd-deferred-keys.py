#!/usr/bin/env python3
"""Exercise explicit post-exit ingestion in a private multi-generation cache."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time


if len(sys.argv) != 4:
    raise SystemExit("usage: test-latcd-deferred-keys.py INSTALL_PREFIX X86_GUEST WORK")
prefix, guest, work = (Path(arg).resolve() for arg in sys.argv[1:])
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


opts = {"LATX_AOT_V2": "1", "LATX_AOT_V2_CACHE_DIR": str(cache),
        "LATX_AOT_V2_DEFERRED_KEYS": "1", "LATX_AOT_V2_REPORT": "1"}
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
        deadline = time.monotonic() + 10
        while not (sock.is_socket() and stats.is_file()):
            assert daemon.poll() is None and time.monotonic() < deadline
            time.sleep(0.02)
        assert run("cold", [runner, guest], opts) == jit
        assert any((cache / ".journals").glob("*/keys"))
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
        assert run("warm", [runner, guest], opts) == jit
        assert re.search(r"aot_lookups=[1-9]\d*", (work / "warm.stderr").read_text())
        assert counters()["compiled"] == 1 and manifest.read_bytes() == before
        run("repeated-flush", flush)
        assert counters()["compiled"] == 1 and manifest.read_bytes() == before
    finally:
        if daemon.poll() is None:
            daemon.terminate()
        daemon.wait(timeout=15)
run("wrong-daemon-mode", command, expected=1)
print("test-latcd-deferred-keys: PASS")
