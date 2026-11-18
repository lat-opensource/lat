#!/usr/bin/env python3
"""Exercise strict external TB-set selection by a shared stage1 bundle."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from tb_key_set import HEADER, RECORD, read_key_set, write_key_set, write_key_set_digest


def run_bundle(bundle, tbset, image, environment):
    try:
        image.unlink()
    except FileNotFoundError:
        pass
    env = dict(environment)
    env.update({
        "LATC_BUNDLE_TBSET": str(tbset),
        "LATC_NATIVE_IMAGE_OUT": str(image),
    })
    return subprocess.run([bundle], env=env, capture_output=True, timeout=120)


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

        home = work / "home"
        named_guest = work / "named-guest"
        missing = work / "missing.tbset"
        home.mkdir()
        environment = {
            **os.environ,
            "HOME": str(home),
            "LATC_EMIT_AOT": "1",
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

        duplicate = work / "duplicate.tbset"
        duplicate.write_bytes(
            HEADER.pack(b"LATTBKS\0", 1, HEADER.size, digest,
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
        outside = work / "outside.tbset"
        write_key_set(Path(guest), outside, [(0x100, 3)], sequence)
        truncated = work / "truncated.tbset"
        truncated.write_bytes(selected_path.read_bytes()[:-1])
        bad_flags = work / "bad-flags.tbset"
        bad_flags.write_bytes(
            selected_path.read_bytes()[:HEADER.size] +
            RECORD.pack(selected[0][0], 1, 0) +
            b"".join(RECORD.pack(rva, flags, 0) for rva, flags in selected[1:]))

        for path in (empty, wrong_digest, outside, truncated, bad_flags):
            rejected = work / (path.stem + ".native")
            result = run_bundle(bundle, path, rejected, environment)
            assert result.returncode != 0, (path, result.stdout, result.stderr)
            assert not rejected.exists(), (path, rejected)

    print("test-external-tbset-selection: PASS")


if __name__ == "__main__":
    main()
