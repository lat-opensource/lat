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

from tb_key_set import CODE64, HEADER, MAGIC, PARALLEL, RECORD, VERSION


ENTRY = 0x1010
PE32_REBASE_SAFE = 1 << 10
PE32_PARTIAL_REBASE = 1 << 11
# LatNativeImageHeaderV2 and LatNativeRelocationV1 on the native little-endian ABI.
NATIVE_RELOCATION_FIELDS = struct.Struct("<QqIIIII4xQQII")
NATIVE_GUEST_ADDRESS = 3


def fixture(pe32):
    data = bytearray(0x800)
    base = 0x400000 if pe32 else 0x140000000
    optional_size = 224 if pe32 else 240
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3c, 0x80)
    struct.pack_into("<4sHHIIIHH", data, 0x80, b"PE\0\0",
                     0x14c if pe32 else 0x8664, 2, 0, 0, 0, optional_size, 2)
    optional = 0x98
    struct.pack_into("<H", data, optional, 0x10b if pe32 else 0x20b)
    struct.pack_into("<I", data, optional + 16, ENTRY)
    struct.pack_into("<I" if pe32 else "<Q", data,
                     optional + (28 if pe32 else 24), base)
    struct.pack_into("<II", data, optional + 32, 0x1000, 0x200)
    struct.pack_into("<II", data, optional + 56, 0x3000, 0x400)
    struct.pack_into("<I", data, optional + (92 if pe32 else 108), 16)
    sections = optional + optional_size
    struct.pack_into("<8sIIII12xI", data, sections, b"renamed", 0x100,
                     0x1000, 0x200, 0x400, 0x60000020)
    struct.pack_into("<8sIIII12xI", data, sections + 40, b".text", 0x300,
                     0x2000, 0x200, 0x600, 0x40000040)
    # The byte 0x40 is inc eax in 32-bit mode, a REX prefix in 64-bit mode.
    data[0x410:0x417] = b"\xb8\x01\x00\x00\x00\x40\xc3"
    return base, data


def write_key(source, output, rva, flags):
    output.write_bytes(HEADER.pack(MAGIC, VERSION, HEADER.size,
                                   file_hash(source.read_bytes()), 1, 0) +
                       RECORD.pack(rva, flags, 0))


def run(argv, failure=None, **kwargs):
    result = subprocess.run(argv, capture_output=True, text=True, **kwargs)
    if failure:
        assert result.returncode and failure in result.stderr, result
    else:
        assert not result.returncode, result
    return result.stdout


def test(latc, work, pe32):
    pe, keys, bundle = (work / name for name in ("test.exe", "keys", "bundle"))
    base, source = fixture(pe32)
    flags = PARALLEL if pe32 else CODE64 | PARALLEL
    pe.write_bytes(source)
    write_key(pe, keys, ENTRY, flags)
    env = os.environ | {"LATC_TBSET_SELECTION": "exact",
                        "LATC_TRUSTED_SOURCE_BLAKE3_256": "0" * 64}
    cmd = [latc, "compile", pe, "-o", bundle, "--runner", latc, "--tbset", keys]

    run(cmd, env=env)
    info = json.loads(run([latc, "inspect", "--json", bundle]))
    assert info["guest_sha256"] == file_hash(source).hex(), info
    assert info["selected_tbs"] == info["tbs"] == 1, info
    data = bundle.read_bytes()
    cfg = info["runner_size"] + info["guest_size"]
    assert data[info["runner_size"]:cfg] == source
    assert struct.unpack_from("<QQ", data, cfg + 56) == (base + 0x1000, 0x100)
    assert struct.unpack_from("<Q", data, cfg + 72)[0] == base + ENTRY

    write_key(pe, keys, ENTRY, flags ^ CODE64)
    run(cmd, "TB key 0 is invalid", env=env)
    write_key(pe, keys, ENTRY, flags)

    run(cmd, "explicit exact TB set", env=env | {"LATC_TBSET_SELECTION": "bounded"})
    run(cmd, "explicit exact TB set", env=env | {"LATC_TBSET_SELECTION": "exact-static"})
    for rva in (0x1100, 0x2000, 0x2200):
        write_key(pe, keys, rva, flags)
        run(cmd, "outside executable source sections", env=env)
    write_key(pe, keys, ENTRY, flags)
    source[-1] = 1
    pe.write_bytes(source)
    run(cmd, "TB key set header is invalid", env=env)
    pe.write_bytes(source[:0x420])
    run(cmd, "invalid PE section bounds", env=env)


def test_worker(latc, runner, wine, work, pe32, fixup=None, direct_call=False,
                mixed_rebase=False, field_opcode=None, extra_fixup=False,
                compare=None, field_tail=b"\xc3"):
    pe, keys, native, config = (work / name for name in
                                ("test.exe", "keys", "native", "effective"))
    base, source = fixture(pe32)
    if mixed_rebase:
        # The rebased entry jumps to the preferred-base-only entry.
        source[0x420:0x422] = b"\xeb\xee"
    if direct_call:
        # A normal call to RVA 0x1020 materializes RVA 0x1015 as its return PC.
        source[0x410:0x417] = b"\xe8\x0b\x00\x00\x00\x90\xc3"
        source[0x420] = 0xc3
    extra = 0
    if field_opcode is not None:
        assert pe32 and fixup is None
        code = field_opcode + struct.pack("<I", base + 0x2080)
        fixup = ENTRY + len(field_opcode)
        if extra_fixup:
            extra = 0x3000 | ((ENTRY + len(code) + 1) & 0xfff)
            code += b"\x05" + struct.pack("<I", base + 0x2084)
        code += field_tail
        source[0x410:0x410 + len(code)] = code
    if compare is not None:
        assert pe32 and fixup is None
        code = b"\x81\xf9" + struct.pack("<I", base + 0x2080) + compare
        fixup = ENTRY + 2
        source[0x410:0x410 + len(code)] = code
    if fixup is not None:
        struct.pack_into("<II", source, 0x98 + 96 + 5 * 8, 0x2000, 12)
        struct.pack_into("<IIHH", source, 0x600, 0x1000, 12,
                         0x3000 | (fixup & 0xfff), extra)
    pe.write_bytes(source)
    flags = PARALLEL if pe32 else CODE64 | PARALLEL
    if mixed_rebase:
        keys.write_bytes(HEADER.pack(MAGIC, VERSION, HEADER.size,
                                     file_hash(source), 2, 0) +
                         RECORD.pack(ENTRY, flags, 0) +
                         RECORD.pack(0x1020, flags, 0))
    else:
        write_key(pe, keys, ENTRY, flags)
    env = os.environ | {"LATX_AOT": "0", "LATX_AOT_V2": "1",
                        "LATX_AOT_V2_AUTOSTART": "0"}
    run([runner, "-latc-translation-config-single", "-latc-translation-config-out",
         config, wine], env=env)
    env |= {"LATC_TBSET_SELECTION": "exact", "LATC_SINGLE_GEN_CONFIG_VERIFY": str(config)}
    scripts = Path(__file__).resolve().parents[1] / "scripts"
    run([scripts / "compile-native-image.sh", "--module", latc, runner,
         pe, native, keys], env=env)
    info = json.loads(run([latc, "inspect-native", "--json", native]))
    assert info["preferred_guest_base"] == base and info["guest_entry"] == base + ENTRY
    assert info["guest_size"] == len(source) and info["tbs"] == 1 + mixed_rebase
    if direct_call:
        data = native.read_bytes()
        offset, count = struct.unpack_from("<QQ", data, 88)
        relocations = NATIVE_RELOCATION_FIELDS.iter_unpack(
            data[offset:offset + count * NATIVE_RELOCATION_FIELDS.size])
        slots = [words for _, target, kind, _, words, *_ in relocations
                 if kind == NATIVE_GUEST_ADDRESS and target == base + ENTRY + 5]
        assert slots == [3], slots
    elif not mixed_rebase and field_opcode is None and compare is None:
        assert info["pc_maps"] == (3 if pe32 else 2), info

    module = work / "module.so"
    run([scripts / "link-aot-v2-module.sh", latc, native,
         runner.parent.parent / "lib", module], env=env)
    module_info = json.loads(run([latc, "inspect-module", "--json", module]))
    assert bool(module_info["module_flags"] & PE32_PARTIAL_REBASE) == mixed_rebase, module_info
    assert bool(module_info["module_flags"] & PE32_REBASE_SAFE) == (
        pe32 and (compare is not None or
                  field_opcode is not None and not extra_fixup or
                  field_opcode is None and fixup is not None and
                  fixup != ENTRY + 1)), module_info
    run([latc, "validate-module-tbset", module, keys])
    exported = work / "exported"
    run([latc, "emit-module-tbset", module, "-o", exported])
    assert exported.read_bytes() == keys.read_bytes()

    write_key(pe, keys, ENTRY, flags ^ CODE64)
    run([latc, "validate-module-tbset", module, keys], "TB key 0 is invalid")
    write_key(pe, keys, ENTRY + 1, flags)
    missing = work / "missing"
    run([latc, "missing-module-tbset", module, keys, "-o", missing])
    assert missing.read_bytes() == keys.read_bytes()


def test_static_pe32(latc, work, config):
    pe, keys = (work / name for name in ("source.exe", "keys"))
    base, source = fixture(True)
    # More than 15 INC instructions cannot be parsed as a chain of REX prefixes.
    source[0x410:0x422] = b"\x40" * 16 + b"\x75\x0e"
    source[0x422:0x428] = b"\xe8\x19\x00\x00\x00\xc3"
    source[0x430:0x433] = b"\xff\xe0\xcc"  # Indirect jump: no fallthrough.
    for offset in (0x440, 0x450, 0x460, 0x470):
        source[offset] = 0xc3
    directories = 0x98 + 96
    struct.pack_into("<II", source, directories, 0x2040, 40)
    struct.pack_into("<II", source, 0x640 + 20, 1, 0)
    struct.pack_into("<I", source, 0x640 + 28, 0x2080)
    struct.pack_into("<I", source, 0x680, 0x1050)
    struct.pack_into("<II", source, directories + 9 * 8, 0x20a0, 24)
    struct.pack_into("<I", source, 0x6a0 + 12, base + 0x20c0)
    struct.pack_into("<II", source, 0x6c0, base + 0x1060, 0)
    # The i386 exception directory must not seed AMD64 .pdata entries.
    struct.pack_into("<II", source, directories + 3 * 8, 0x20d0, 12)
    struct.pack_into("<III", source, 0x6d0, 0x1070, 0x1071, 0)
    pe.write_bytes(source)
    emit = [latc, "emit-static-tbset", pe, "-o", keys]
    run(emit, "requires an effective translation configuration")
    run(emit + ["--translation-config", config])
    data = keys.read_bytes()
    entries = [ENTRY, 0x1022, 0x1027, 0x1030, 0x1040, 0x1050, 0x1060]
    assert list(RECORD.iter_unpack(data[HEADER.size:])) == [
        (rva, PARALLEL, 0) for rva in entries]
    env = os.environ | {"LATC_TBSET_SELECTION": "exact-static",
                        "LATC_WRITE_PLAN_CFG": "0",
                        "LATC_SINGLE_GEN_CONFIG_VERIFY": str(config)}
    plan = work / "plan"
    run([latc, "plan-tbset", pe, keys, plan, "--static", "--batch-size", "4"], env=env)
    parts = run([latc, "list-tbplan", pe, plan]).splitlines()
    first, second = (work / name for name in ("first", "second"))
    run([latc, "split-tbset", keys, first, second, pe])
    assert len(parts) == 2
    assert all(line.startswith("exact-static ") for line in parts)
    assert b"".join((plan / line.split()[1]).read_bytes()[HEADER.size:]
                    for line in parts) == data[HEADER.size:]
    assert (first.read_bytes()[HEADER.size:] + second.read_bytes()[HEADER.size:]
            == data[HEADER.size:])


if __name__ == "__main__":
    if len(sys.argv) not in (2, 4):
        sys.exit(f"usage: {sys.argv[0]} LATC [RUNNER WINE_ELF]")
    latc = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="latc-pe-tbset-") as directory:
        for pe32 in (False, True):
            work = Path(directory) / ("i386" if pe32 else "amd64")
            work.mkdir()
            test(latc, work, pe32)
            if len(sys.argv) == 4:
                test_worker(latc, *map(lambda path: Path(path).resolve(), sys.argv[2:]),
                            work, pe32)
        if len(sys.argv) == 4:
            runner, wine = (Path(path).resolve() for path in sys.argv[2:])
            work = Path(directory) / "i386-static"
            work.mkdir()
            test_static_pe32(latc, work, Path(directory) / "i386" / "effective")
            for fixup in (ENTRY - 4, ENTRY + 1, ENTRY + 7):
                work = Path(directory) / f"i386-fixup-{fixup:x}"
                work.mkdir()
                test_worker(latc, runner, wine, work, True, fixup)
            work = Path(directory) / "i386-call-return"
            work.mkdir()
            test_worker(latc, runner, wine, work, True, direct_call=True)
            work = Path(directory) / "i386-mixed-rebase"
            work.mkdir()
            test_worker(latc, runner, wine, work, True, ENTRY + 1, mixed_rebase=True)
            for name, opcode in (("absolute", b"\x8b\x05"),
                                 ("indexed", b"\x8b\x04\x85"),
                                 ("base", b"\x8b\x80"),
                                 ("base-indexed", b"\x8b\x84\x88"),
                                 ("moffs", b"\xa1"),
                                 ("lea-indexed", b"\x8d\x04\x85"),
                                 ("unproved-immediate", b"\x8b\x05")):
                work = Path(directory) / f"i386-disp32-{name}"
                work.mkdir()
                test_worker(latc, runner, wine, work, True, field_opcode=opcode,
                            extra_fixup=name == "unproved-immediate")
            work = Path(directory) / "i386-push-imm32"
            work.mkdir()
            test_worker(latc, runner, wine, work, True, field_opcode=b"\x68",
                        field_tail=b"\x58\xc3")
            for name, opcode in (("register", b"\xb8"),
                                 ("memory", b"\xc7\x41\x04")):
                work = Path(directory) / f"i386-mov-imm32-{name}"
                work.mkdir()
                test_worker(latc, runner, wine, work, True, field_opcode=opcode)
            for name, tail in (("standalone", b"\xc3"),
                               ("branch", b"\x74\x01\xc3\xc3")):
                work = Path(directory) / f"i386-cmp32-{name}"
                work.mkdir()
                test_worker(latc, runner, wine, work, True, compare=tail)
    print("test-pe-tbset: PASS")
