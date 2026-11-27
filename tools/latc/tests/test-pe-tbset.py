#!/usr/bin/env python3
"""Exercise original PE identity and executable RVAs in an exact bundle."""

from file_digest import file_hash
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from tb_key_set import write_key_set


BASE = 0x140000000
ENTRY = 0x1010


def fixture():
    data = bytearray(0x800)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 0x80)
    struct.pack_into("<4sHHIIIHH", data, 0x80, b"PE\0\0", 0x8664, 2,
                     0, 0, 0, 240, 2)
    optional = 0x98
    struct.pack_into("<H", data, optional, 0x20b)
    struct.pack_into("<I", data, optional + 16, ENTRY)
    struct.pack_into("<QII", data, optional + 24, BASE, 0x1000, 0x200)
    struct.pack_into("<II", data, optional + 56, 0x3000, 0x400)
    struct.pack_into("<I", data, optional + 108, 16)
    sections = optional + 240
    struct.pack_into("<8sIIII12xI", data, sections, b"renamed", 0x100,
                     0x1000, 0x200, 0x400, 0x60000020)
    struct.pack_into("<8sIIII12xI", data, sections + 40, b".text", 0x300,
                     0x2000, 0x200, 0x600, 0x40000040)
    data[0x410:0x413] = b"\x31\xc0\xc3"  # xor eax, eax; ret
    return data


def test(latc, work):
    pe, keys, bundle = (work / name for name in ("test.exe", "keys", "bundle"))
    source = fixture()
    pe.write_bytes(source)
    write_key_set(pe, keys, [(ENTRY, 3)])
    env = os.environ | {"LATC_TBSET_SELECTION": "exact",
                        "LATC_TRUSTED_SOURCE_BLAKE3_256": "0" * 64}
    cmd = [latc, "compile", pe, "-o", bundle, "--runner", latc, "--tbset", keys]

    def run(argv, failure=None, **kwargs):
        result = subprocess.run(argv, capture_output=True, text=True, **kwargs)
        if failure:
            assert result.returncode and failure in result.stderr, result
        else:
            assert not result.returncode, result
        return result.stdout

    run(cmd, env=env)
    info = json.loads(run([latc, "inspect", "--json", bundle]))
    assert info["guest_sha256"] == file_hash(source).hex(), info
    assert info["selected_tbs"] == info["tbs"] == 1, info
    data = bundle.read_bytes()
    cfg = info["runner_size"] + info["guest_size"]
    assert data[info["runner_size"]:cfg] == source
    assert struct.unpack_from("<QQ", data, cfg + 56) == (BASE + 0x1000, 0x100)
    assert struct.unpack_from("<Q", data, cfg + 72)[0] == BASE + ENTRY

    run(cmd, "explicit exact TB set", env=env | {"LATC_TBSET_SELECTION": "bounded"})
    run(cmd, "explicit exact TB set", env=env | {"LATC_TBSET_SELECTION": "exact-static"})
    for rva in (0x1100, 0x2000, 0x2200):
        write_key_set(pe, keys, [(rva, 3)])
        run(cmd, "outside executable source sections", env=env)
    write_key_set(pe, keys, [(ENTRY, 3)])
    source[-1] = 1
    pe.write_bytes(source)
    run(cmd, "TB key set header is invalid", env=env)
    pe.write_bytes(source[:0x420])
    run(cmd, "invalid PE section bounds", env=env)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="latc-pe-tbset-") as directory:
        test(Path(sys.argv[1]).resolve(), Path(directory))
    print("test-pe-tbset: PASS")
