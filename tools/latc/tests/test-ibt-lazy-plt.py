"""Find the initial x86-64 IBT PLT dispatch target through DT_JMPREL."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from tb_key_set import read_key_set


def fixture(kind, slot_target, stub_slot, ordinal, resolver, exec_plt):
    data = bytearray(0x2400)
    data[:16] = b'\x7fELF\x02\x01\x01' + b'\0' * 9
    struct.pack_into('<HHIQQQIHHHHHH', data, 16, 3, 62, 1, 0x200, 64,
                     0x2200, 0, 64, 56, 3, 64, 8, 1)
    for i, (typ, flags, off, size, align) in enumerate((
            (1, 5, 0, 0x1000, 0x1000), (1, 6, 0x1000, 0x1000, 0x1000),
            (2, 6, 0x1100, 128, 8))):
        struct.pack_into('<IIQQQQQQ', data, 64 + 56*i, typ, flags, off,
                         off, off, size, size, align)

    def stub(addr, index, dest):
        return bytes.fromhex('f30f1efa 68') + struct.pack(
            '<IBi', index, 0xe9, dest - addr - 14) + b'\x66\x90'

    data[0x200:0x206] = b'\xe8' + struct.pack('<i', 0x2c0 - 0x205) + b'\xc3'
    data[0x240:0x250] = bytes.fromhex('ff35c20f0000 ff25c40f0000 0f1f4000')
    data[0x250:0x260] = stub(0x250, 1, 0x240)
    data[0x260:0x270] = stub(0x260, ordinal, resolver)
    data[0x2c0:0x2d0] = bytes.fromhex('f30f1efa ff25') + struct.pack(
        '<i', stub_slot - 0x2ca) + bytes.fromhex('660f1f440000')
    struct.pack_into('<Q', data, 0x1218, slot_target)
    struct.pack_into('<Q', data, 0x1220, 0x260)  # Not loader-owned.
    struct.pack_into('<QQq', data, 0x350, 0x1218, (1 << 32) | kind, 0)
    dynamic = ((7, 0), (8, 0), (9, 24), (23, 0x350), (2, 24), (20, 7),
               (3, 0x1200), (0, 0))
    for i, (tag, val) in enumerate(dynamic):
        struct.pack_into('<qQ', data, 0x1100 + 16*i, tag, val)

    names = b'\0.shstrtab\0.text\0.plt\0.plt.sec\0.rela.plt\0.dynamic\0.got.plt\0'
    data[0x2000:0x2000 + len(names)] = names
    sections = (
        (b'.shstrtab\0', 3, 0, 0, 0x2000, len(names), 0, 1, 0),
        (b'.text\0', 1, 6, 0x200, 0x200, 6, 0, 16, 0),
        (b'.plt\0', 1, 6 if exec_plt else 2, 0x240, 0x240, 48, 0, 16, 16),
        (b'.plt.sec\0', 1, 6, 0x2c0, 0x2c0, 16, 0, 16, 16),
        (b'.rela.plt\0', 4, 2, 0x350, 0x350, 24, 7, 8, 24),
        (b'.dynamic\0', 6, 3, 0x1100, 0x1100, 128, 0, 8, 16),
        (b'.got.plt\0', 1, 3, 0x1200, 0x1200, 40, 0, 8, 8),
    )
    for i, (name, typ, flags, addr, off, size, info, align, entsize) in enumerate(
            sections, 1):
        struct.pack_into('<IIQQQQIIQQ', data, 0x2200 + i*64,
                         names.index(name), typ, flags, addr, off, size,
                         0, info, align, entsize)
    return data


def keys(path):
    return set(read_key_set(path)[2])


def main():
    latc = sys.argv[1]
    cases = (
        ('ibt-lazy', 7, 0x260, 0x1218, 0, 0x240, True, True),
        ('wrong-reloc', 6, 0x260, 0x1218, 0, 0x240, True, False),
        ('unconsumed-slot', 7, 0x260, 0x1220, 0, 0x240, True, False),
        ('wrong-target', 7, 0x261, 0x1218, 0, 0x240, True, False),
        ('wrong-ordinal', 7, 0x260, 0x1218, 1, 0x240, True, False),
        ('wrong-resolver', 7, 0x260, 0x1218, 0, 0x24c, True, False),
        ('non-executable', 7, 0x260, 0x1218, 0, 0x240, False, False),
    )
    with tempfile.TemporaryDirectory(prefix='latc-ibt-lazy-plt-') as work:
        root = Path(work)
        for name, *setup, expected in cases:
            guest = root / (name + '.elf')
            tbset = root / (name + '.tbset')
            plan = root / name
            guest.write_bytes(fixture(*setup))
            subprocess.run([latc, 'emit-static-tbset', guest, '-o', tbset],
                           check=True)
            subprocess.run([latc, 'plan-tbset', guest, tbset, plan, '--static'],
                           check=True)
            planned = set().union(*(keys(f) for f in plan.glob('*.tbset')))
            for result in (keys(tbset), planned):
                assert {(0x200, 3), (0x2c0, 3)} <= result, (name, result)
                assert ((0x260, 3) in result) == expected, (name, result)
                assert (0x261, 3) not in result, (name, result)
    print('test-ibt-lazy-plt: PASS')


if __name__ == '__main__':
    main()
