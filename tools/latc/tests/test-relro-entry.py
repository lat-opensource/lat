"""Check static roots from actual RIP-relative transfers via RELRO slots."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def fixture(opcode, relro, target, target_code):
    data = bytearray(0x3500)
    data[:16] = b'\x7fELF\x02\x01\x01' + b'\0' * 9
    struct.pack_into('<HHIQQQIHHHHHH', data, 16, 3, 62, 1, 0x1000,
                     64, 0x3200, 0, 64, 56, 4, 64, 10, 1)
    for i, (typ, flags, off, size, align) in enumerate((
            (1, 5, 0, 0x2000, 0x1000), (1, 6, 0x2000, 0x1000, 0x1000),
            (2, 6, 0x2100, 128, 8),
            (0x6474e552 if relro else 0, 4, 0x2000, 0x1000, 1))):
        struct.pack_into('<IIQQQQQQ', data, 64 + 56*i, typ, flags, off,
                         off, off, size, size, align)
    dynamic = ((7, 0x900), (8, 48), (9, 24), (5, 0x800), (10, 1),
               (6, 0x820), (11, 24), (0, 0))
    for i, dyn in enumerate(dynamic):
        struct.pack_into('<QQ', data, 0x2100 + 16*i, *dyn)
    struct.pack_into('<QQqQQq', data, 0x900, 0x2000, 8, target,
                     0x2008, 8, 0x1060)
    # The first slot is consumed by the entry; the second is never read.
    entry = opcode + struct.pack('<i', 0x2000 - 0x1000 - len(opcode) - 4)
    entry += bytes.fromhex('89c7 b83c000000 0f05')
    data[0x1000:0x1080] = b'\xcc' * 0x80
    data[0x1000:0x1000 + len(entry)] = entry
    data[0x1040:0x1040 + len(target_code)] = target_code
    data[0x1060:0x1066] = bytes.fromhex('554889e55dc3')
    names = (b'\0.shstrtab\0.text\0.data.rel.ro\0.rela.dyn\0.symtab\0.strtab\0'
             b'.dynamic\0.dynsym\0.dynstr\0')
    data[0x3000:0x3000 + len(names)] = names
    data[0x3080:0x3088] = b'\0_start\0'
    struct.pack_into('<IBBHQQ', data, 0x3100 + 24, 1, 0x12, 0, 2,
                     0x1000, len(entry))
    sections = (
        (b'.shstrtab', 3, 0, 0, 0x3000, len(names), 0, 0, 1, 0),
        (b'.text', 1, 6, 0x1000, 0x1000, 0x80, 0, 0, 16, 0),
        (b'.data.rel.ro', 1, 3, 0x2000, 0x2000, 16, 0, 0, 8, 0),
        (b'.rela.dyn', 4, 2, 0x900, 0x900, 48, 8, 0, 8, 24),
        (b'.symtab', 2, 0, 0, 0x3100, 48, 6, 1, 8, 24),
        (b'.strtab', 3, 0, 0, 0x3080, 8, 0, 0, 1, 0),
        (b'.dynamic', 6, 3, 0x2100, 0x2100, 128, 9, 0, 8, 16),
        (b'.dynsym', 11, 2, 0x820, 0x820, 24, 9, 1, 8, 24),
        (b'.dynstr', 3, 2, 0x800, 0x800, 1, 0, 0, 1, 0),
    )
    for i, (name, *fields) in enumerate(sections, 1):
        struct.pack_into('<IIQQQQIIQQ', data, 0x3200 + i*64,
                         names.index(name), *fields)
    return data


def keys(file):
    data = file.read_bytes()
    assert data[:8] == b'LATTBKS\0'
    count, = struct.unpack_from('<Q', data, 48)
    assert len(data) == 64 + count * 16
    return {(rva, flags) for rva, flags, _ in struct.iter_unpack('<QII', data[64:])}


def main():
    latc = sys.argv[1]
    normal = bytes.fromhex('b82a000000 c3')
    evex = bytes.fromhex('62f17c4858c1 c3')
    call, jump = b'\xff\x15', b'\xff\x25'
    cases = (
        ('no-relro', call, False, 0x1040, normal, False),
        ('relro-call', call, True, 0x1040, normal, True),
        ('relro-jump', jump, True, 0x1040, normal, True),
        ('data-target', call, True, 0x2008, normal, False),
        ('mid-instruction', call, True, 0x1007, normal, False),
        ('bad-encoding', call, True, 0x1040, b'\x0f\xff', False),
        ('build-disabled', call, True, 0x1040, evex, False),
    )
    with tempfile.TemporaryDirectory(prefix='latc-relro-entry-') as temp:
        root = Path(temp)
        for name, op, relro, target, code, found in cases:
            guest = root / (name + '.elf')
            guest.write_bytes(fixture(op, relro, target, code))
            tbset, plan = root / (name + '.tbset'), root / name
            subprocess.run([latc, 'emit-static-tbset', guest, '-o', tbset], check=True)
            subprocess.run([latc, 'plan-tbset', guest, tbset, plan, '--static'], check=True)
            raw = keys(tbset)
            planned = set().union(*(keys(f) for f in plan.glob('*.tbset')))
            for result in (raw, planned):
                assert (0x1000, 3) in result and (0x1006, 3) in result, name
                assert (0x1060, 3) not in result, name
                assert ((target, 3) in result) == found, (name, result)
    print('test-relro-entry: PASS')


if __name__ == '__main__':
    main()
