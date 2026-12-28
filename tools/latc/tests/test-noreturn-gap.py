"""A no-return PLT tail cannot seed gap data, but independent calls can."""

from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from tb_key_set import read_key_set


def elf_fixture(terminal_name):
    data = bytearray(0x2400)
    data[:16] = b'\x7fELF\x02\x01\x01' + b'\0' * 9
    struct.pack_into('<HHIQQQIHHHHHH', data, 16, 3, 62, 1, 0x1000,
                     64, 0x2100, 0, 64, 56, 1, 64, 9, 1)
    struct.pack_into('<IIQQQQQQ', data, 64, 1, 5, 0, 0, 0, len(data), len(data), 0x1000)

    data[0x1000:0x1040] = b'\xcc' * 64
    data[0x1000:0x100a] = b'\xe8' + struct.pack('<i', 0x1020 - 0x1005) + \
        b'\xe8' + struct.pack('<i', 0x1100 - 0x100a)
    # Padding reaches the next alignment boundary, followed by unrooted bytes
    # that can decode as a cycle.
    data[0x100a:0x1014] = bytes.fromhex('660f1f440000 eb00 ebfc')
    # An independently called helper in the same gap has a real successor.
    data[0x1020:0x1022] = bytes.fromhex('eb06')
    data[0x1028] = data[0x1030] = 0xc3
    data[0x1100:0x1106] = b'\xff\x25' + struct.pack('<i', 0x1300 - 0x1106)

    dynstr = b'\0' + terminal_name + b'\0'
    names = b'\0.shstrtab\0.text\0.plt\0.symtab\0.strtab\0.dynsym\0.dynstr\0.rela.plt\0'
    data[0x2000:0x2000 + len(names)] = names
    symbols = b'\0_start\0other\0'
    data[0x1800:0x1800 + len(symbols)] = symbols
    data[0x1900:0x1900 + len(dynstr)] = dynstr
    struct.pack_into('<IBBHQQ', data, 0x1400 + 24, 1, 0x12, 0, 2, 0x1000, 10)
    struct.pack_into('<IBBHQQ', data, 0x1400 + 48, 8, 0x12, 0, 2, 0x1030, 1)
    struct.pack_into('<IBBHQQ', data, 0x1500 + 24, 1, 0x12, 0, 0, 0, 0)
    struct.pack_into('<QQq', data, 0x1600, 0x1300, (1 << 32) | 7, 0)

    sections = (
        (b'.shstrtab', 3, 0, 0, 0x2000, len(names), 0, 0, 1, 0),
        (b'.text', 1, 6, 0x1000, 0x1000, 64, 0, 0, 16, 0),
        (b'.plt', 1, 6, 0x1100, 0x1100, 16, 0, 0, 16, 16),
        (b'.symtab', 2, 0, 0, 0x1400, 72, 5, 1, 8, 24),
        (b'.strtab', 3, 0, 0, 0x1800, len(symbols), 0, 0, 1, 0),
        (b'.dynsym', 11, 2, 0x1500, 0x1500, 48, 7, 1, 8, 24),
        (b'.dynstr', 3, 2, 0x1900, 0x1900, len(dynstr), 0, 0, 1, 0),
        (b'.rela.plt', 4, 2, 0x1600, 0x1600, 24, 6, 3, 8, 24),
    )
    for i, (name, *header) in enumerate(sections, 1):
        struct.pack_into('<IIQQQQIIQQ', data, 0x2100 + i * 64,
                         names.index(name), *header)
    return data


def main():
    latc = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix='latc-noreturn-gap-') as temp:
        root = Path(temp)
        for symbol in (b'__stack_chk_fail', b'ordinary_call'):
            guest = root / (symbol.decode() + '.elf')
            guest.write_bytes(elf_fixture(symbol))
            tbset = guest.with_suffix('.tbset')
            subprocess.run([latc, 'emit-static-tbset', guest, '-o', tbset], check=True)
            plan = root / (symbol.decode() + '-plan')
            subprocess.run([latc, 'plan-tbset', guest, tbset, plan], check=True)
            planned = set().union(*(read_key_set(f)[2] for f in plan.glob('*.tbset')))
            for keys in (read_key_set(tbset)[2], planned):
                for real in (0x1000, 0x1005, 0x1020, 0x1028, 0x1030):
                    assert (real, 3) in keys, (symbol, hex(real))
                for pc in (0x100a, 0x1010, 0x1012):
                    assert ((pc, 3) in keys) == (symbol == b'ordinary_call'), (symbol, hex(pc))
    print('test-noreturn-gap: PASS')


if __name__ == '__main__':
    main()
