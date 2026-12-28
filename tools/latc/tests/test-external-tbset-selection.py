#!/usr/bin/env python3
"""Exercise strict external TB-set selection by a shared stage1 bundle."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

from tb_key_set import HEADER, RECORD, read_key_set, write_key_set, write_key_set_digest


def run_bundle(bundle, tbset, image, environment):
    try:
        image.unlink()
    except FileNotFoundError:
        pass
    env = dict(environment)
    env["LATC_NATIVE_IMAGE_OUT"] = str(image)
    if tbset is None:
        env.pop("LATC_BUNDLE_TBSET", None)
    else:
        env["LATC_BUNDLE_TBSET"] = str(tbset)
    return subprocess.run([bundle], env=env, capture_output=True, timeout=120)


def check_pack_cache_policy(latc, runner, runtime, work, environment):
    latcd = Path(latc).with_name("latcd")
    if not latcd.is_file():
        return  # The standalone bundle test also accepts a compiler-only tree.
    sock = work / "pack.sock"
    env = {**environment, "LATCD_SINGLE_GENERATION": "0", "LATC_TBSET_SELECTION": "exact"}

    def check(cache, flag=None, policy=None, *, flush_only=True):
        command = [latcd, "--serve", "--socket", sock,
                   "--cache-dir", cache, "--latc", latc, "--runner", runner,
                   "--runtime-dir", runtime]
        if flush_only:
            command.append("--flush-only")
        if flag:
            command.append(flag)
        with subprocess.Popen(command, env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE) as daemon:
            try:
                if policy is None:
                    _, error = daemon.communicate(timeout=10)
                    assert daemon.returncode == 1, error
                    assert b"different or unreadable publication mode" in error, error
                    return
                deadline = time.monotonic() + 10
                while not sock.is_socket():
                    assert daemon.poll() is None and time.monotonic() < deadline
                    time.sleep(0.02)
                assert (cache / ".latcd.lock").read_bytes()[:2] == policy + b"\n"
            finally:
                if daemon.poll() is None:
                    daemon.terminate()
                    assert daemon.wait(timeout=10) == 0

    plain = work / "plain-cache"
    experimental = work / "ranges-cache"
    check(plain, "--no-exact-pack-ranges", b"M")
    check(plain, policy=b"M")
    check(plain, "--exact-pack-ranges")
    check(experimental, policy=b"R")
    check(experimental, policy=b"R")
    check(experimental, "--exact-pack-ranges", b"R")
    check(experimental, "--no-exact-pack-ranges")
    check(experimental, flush_only=False)
    check(work / "no-flush-only", policy=b"M", flush_only=False)
    legacy = work / "legacy-cache"
    legacy.mkdir()
    (legacy / ".tbsets").mkdir()
    check(legacy, policy=b"M")


def main():
    latc = str(Path(sys.argv[1]).resolve())
    runner = str(Path(sys.argv[2]).resolve())
    runtime = str(Path(sys.argv[3]).resolve())
    guest = str(Path(sys.argv[4]).resolve())
    with tempfile.TemporaryDirectory(prefix="latc-external-tbset-") as temporary:
        work = Path(temporary)
        all_keys = work / "all.tbset"
        subprocess.run([latc, "emit-static-tbset", guest, "-o", str(all_keys)],
                       check=True, capture_output=True)
        digest, sequence, records = read_key_set(all_keys)
        assert records
        selected = records[:min(3, len(records))]

        selected_path = work / "selected.tbset"
        write_key_set(Path(guest), selected_path, selected, sequence)
        bundle = work / "base.la64"
        subprocess.run([latc, "compile", guest, "-o", str(bundle),
                        "--runner", runner], check=True, capture_output=True)
        ranges = work / "ranges.la64"
        result = subprocess.run(
            [latc, "compile", guest, "-o", str(ranges), "--runner", runner,
             "--ranges-only"], check=True, capture_output=True,
            env={**os.environ, "LATC_COMPILE_TIMING": "1"})
        assert b" mode=ranges " in result.stderr, result.stderr
        info = json.loads(subprocess.check_output([latc, "inspect", "--json", str(ranges)]))
        assert info["functions"] == info["tbs"] == info["edges"] == 0, info

        home = work / "home"
        named_guest = work / "named-guest"
        missing = work / "missing.tbset"
        home.mkdir()
        environment = {
            **os.environ,
            "HOME": str(home),
            "LATC_EMIT_AOT": "1",
            "LATC_COMPILE_TIMING": "1",
            "LATC_AOT_THREADS": "2",
            "LATC_NAMED_GUEST": str(named_guest),
            "LATC_NATIVE_MISSING_OUT": str(missing),
            "LATX_AOT": "1",
            "LATX_AOT_V2": "0",
            "LATX_AOT_V2_AUTOSTART": "0",
            "LD_LIBRARY_PATH": runtime,
            "TMPDIR": str(work),
        }

        image = work / "selected.native"
        result = run_bundle(bundle, selected_path, image, environment)
        assert result.returncode == 0, result.stderr
        info = json.loads(subprocess.check_output(
            [latc, "inspect-native", "--json", str(image)]))
        assert info["tbs"] == len(selected), (info, selected)

        for policy, experiment, cfg_mode in (("exact", "0", b"full"),
                                             ("exact", "1", b"ranges"),
                                             ("exact-static", "1", b"full")):
            sources = work / f"pack-{policy}-{experiment}"
            result = subprocess.run(
                [latc, "emit-aot-v2", image, sources, guest, selected_path],
                env={**environment, "LATC_TBSET_SELECTION": policy,
                     "LATC_EXACT_PACK_RANGES": experiment},
                check=True, capture_output=True)
            assert any(b" role=emit_aot_v2 " in line and
                       b" mode=" + cfg_mode + b" " in line
                       for line in result.stderr.splitlines()), result.stderr
            assert (sources / "module.S").stat().st_size

        module = work / "selected.so"
        subprocess.run([latc, "compile-module", guest, "-o", module,
                        "--runner", runner, "--runtime-dir", runtime,
                        "--tbset", selected_path], check=True, capture_output=True,
                       env={**environment, "LATC_TBSET_SELECTION": "exact",
                            "LATC_EXACT_PACK_RANGES": "1"})
        published = work / "published.tbset"
        subprocess.run([latc, "emit-module-tbset", module, "-o", published], check=True)
        assert read_key_set(published)[2] == selected

        duplicate = work / "duplicate.tbset"
        duplicate.write_bytes(
            HEADER.pack(b"LATTBKS\0", 3, HEADER.size, digest,
                        len(selected) + 1, sequence) +
            b"".join(RECORD.pack(rva, flags, 0) for rva, flags in selected) +
            RECORD.pack(selected[0][0], selected[0][1], 0))
        duplicate_image = work / "duplicate.native"
        result = run_bundle(bundle, duplicate, duplicate_image, environment)
        assert result.returncode == 0, result.stderr
        info = json.loads(subprocess.check_output(
            [latc, "inspect-native", "--json", str(duplicate_image)]))
        assert info["tbs"] == len(selected), (info, selected)

        empty = work / "empty.tbset"
        write_key_set_digest(digest, empty, [])
        wrong_digest = work / "wrong-digest.tbset"
        write_key_set_digest(bytes([digest[0] ^ 1]) + digest[1:], wrong_digest,
                             selected)
        invalid_sources = work / "pack-invalid"
        result = subprocess.run(
            [latc, "emit-aot-v2", image, invalid_sources, guest, wrong_digest],
            env={**environment, "LATC_TBSET_SELECTION": "exact",
                 "LATC_EXACT_PACK_RANGES": "1"}, capture_output=True)
        assert result.returncode != 0 and not (invalid_sources / "module.S").exists()
        outside = work / "outside.tbset"
        write_key_set(Path(guest), outside, [(0x100, 3)], sequence)
        truncated = work / "truncated.tbset"
        truncated.write_bytes(selected_path.read_bytes()[:-1])
        bad_flags = work / "bad-flags.tbset"
        bad_flags.write_bytes(
            selected_path.read_bytes()[:HEADER.size] +
            RECORD.pack(selected[0][0], 1, 0) +
            b"".join(RECORD.pack(rva, flags, 0) for rva, flags in selected[1:]))
        overflow = work / "overflow.tbset"
        write_key_set_digest(digest, overflow, [((1 << 64) - 1, 3)])
        excessive = work / "excessive.tbset"
        excessive.write_bytes(HEADER.pack(b"LATTBKS\0", 3, HEADER.size, digest,
                                          (1 << 64) - 1, sequence))
        one = work / "one.tbset"
        write_key_set_digest(digest, one, selected[:1], sequence)
        for path, count in ((selected_path, len(selected)),
                            (duplicate, len(selected)), (one, 1)):
            image = work / "ranges.native"
            result = run_bundle(ranges, path, image, environment)
            assert result.returncode == 0, result.stderr
            capacity = re.search(rb"metadata keys=(\d+) threads=(\d+) per_region=(\d+) bytes=(\d+)",
                                 result.stderr)
            assert capacity is not None, result.stderr
            keys, threads, per_region, size = map(int, capacity.groups())
            assert keys == count and threads == 2 and size > 0, capacity.groups()
            assert per_region == (keys + threads - 1) // threads, capacity.groups()
            info = json.loads(subprocess.check_output(
                [latc, "inspect-native", "--json", str(image)]))
            assert info["tbs"] == count, (info, selected)

        for path in (empty, wrong_digest, outside, truncated, bad_flags):
            rejected = work / (path.stem + ".native")
            result = run_bundle(bundle, path, rejected, environment)
            assert result.returncode != 0, (path, result.stdout, result.stderr)
            assert not rejected.exists(), (path, rejected)

        for path in (None, empty, wrong_digest, outside, truncated, bad_flags,
                     overflow, excessive):
            rejected = work / "rejected-ranges.native"
            result = run_bundle(ranges, path, rejected, environment)
            assert result.returncode != 0, (path, result.stdout, result.stderr)
            assert b"metadata keys=" not in result.stderr, (path, result.stderr)
            assert not rejected.exists(), (path, rejected)

        rejected = work / "disabled-ranges.native"
        result = run_bundle(ranges, one, rejected,
                            {**environment, "LATC_DISABLE_PRETRANSLATE": "1"})
        assert result.returncode != 0 and not rejected.exists(), result.stderr

        check_pack_cache_policy(latc, runner, runtime, work, environment)

    print("test-external-tbset-selection: PASS")


if __name__ == "__main__":
    main()
