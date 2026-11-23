"""Distinguish an unwind PC from the Linux x86-64 signal restorer entry."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from tb_key_set import read_key_set


def fixture(signal, syscall, extent, executable):
    data = bytearray(0x800)
    data[:16] = b'\x7fELF\x02\x01\x01' + b'\0' * 9
    struct.pack_into('<HHIQQQIHHHHHH', data, 16, 3, 62, 1, 0x200, 64,
                     0x680, 0, 64, 56, 1, 64, 5, 1)
    struct.pack_into('<IIQQQQQQ', data, 64, 1, 5, 0, 0, 0, len(data),
                     len(data), 0x1000)
    data[0x200:0x208] = bytes.fromhex('31ff b83c000000 cc')
    # The FDE starts on the final byte of a multibyte alignment NOP.
    data[0x23c:0x249] = bytes.fromhex('0f1f4000 48c7c0') + struct.pack(
        '<I', syscall) + b'\x0f\x05'
    aug = b'zRS\0' if signal else b'zR\0'
    cie = b'\0' * 4 + b'\x01' + aug + bytes.fromhex('01 78 10 01 1b')
    cie = struct.pack('<I', len(cie)) + cie
    fde = struct.pack('<IiIB', len(cie) + 4,
                      0x23f - (0x400 + len(cie) + 8), extent, 0)
    frames = cie + struct.pack('<I', len(fde)) + fde
    data[0x400:0x400 + len(frames)] = frames
    names = b'\0.shstrtab\0.text\0.restorer\0.eh_frame\0'
    data[0x600:0x600 + len(names)] = names
    for idx, (name, typ, flags, addr, off, size) in enumerate((
            (b'.shstrtab', 3, 0, 0, 0x600, len(names)),
            (b'.text', 1, 6, 0x200, 0x200, 8),
            (b'.restorer', 1, 6 if executable else 2, 0x23c, 0x23c, 13),
            (b'.eh_frame', 1, 2, 0x400, 0x400, len(frames))), 1):
        struct.pack_into('<IIQQQQIIQQ', data, 0x680 + idx*64,
                         names.index(name), typ, flags, addr, off, size,
                         0, 0, 1, 0)
    return data


def keys(path):
    return set(read_key_set(path)[2])


def main():
    latc = sys.argv[1]
    cases = (
        ('signal-restorer', True, 15, 10, True, True),
        ('ordinary-fde', False, 15, 10, True, False),
        ('other-syscall', True, 16, 10, True, False),
        ('short-fde', True, 15, 8, True, False),
        ('non-executable', True, 15, 10, False, False),
    )
    with tempfile.TemporaryDirectory(prefix='latc-signal-restorer-') as work:
        root = Path(work)
        for name, signal, syscall, extent, executable, expected in cases:
            guest = root / (name + '.elf')
            tbset = root / (name + '.tbset')
            plan = root / name
            guest.write_bytes(fixture(signal, syscall, extent, executable))
            subprocess.run([latc, 'emit-static-tbset', guest, '-o', tbset],
                           check=True)
            subprocess.run([latc, 'plan-tbset', guest, tbset, plan, '--static'],
                           check=True)
            planned = set().union(*(keys(f) for f in plan.glob('*.tbset')))
            for result in (keys(tbset), planned):
                assert (0x200, 3) in result, (name, result)
                assert ((0x240, 3) in result) == expected, (name, result)
    print('test-signal-restorer-entry: PASS')


if __name__ == '__main__':
    main()
