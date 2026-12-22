#!/usr/bin/env python3
"""Exercise independent mapping replay and fail-closed classification."""

import mmap
import runpy
import sys


def test(implementation):
    p = runpy.run_path(implementation)
    rec = p['RECORD']
    base = p['EVENTS_OFFSET']
    size = base + p['MAX_EVENTS'] * rec.size
    r = p['PAGE_EXEC'] | p['PAGE_VALID']
    anon = r | p['PAGE_ANON']
    events = [
        ('IMAGE', 1, 0, 0, 11, 90, 10),
        ('MAP', 1, 0x10000, 0x3000, 0x4000, 7, 8, 3),
        ('PROTECT', 1, 0x11000, 0x1000, 5),
        ('MAP', 1, 0x11000, 0x1000, 0, 0, 0, 5),
        ('IMAGE', 2, 1, 4, 12, 90, 11),
        ('MISS', 2, 0x11002, 3, r, 0, 1, 8),
        ('MISS', 1, 0x11002, 3, anon, 0, 1),
        ('REMAP', 2, 0x11000, 0x1000, 0x14000, 0x2000, 0, 5),
        ('MISS', 2, 0x14002, 3, r, 0, 1),
        ('MISS', 2, 0x15002, 3, r, 0, 1),
        ('WRITE', 2, 0x14000, 0x1000, 1),
        ('IMAGE', 3, 2, 0, 12, 90, 12),
        ('MAP', 3, 0x14000, 0x1000, 0x1000, 17, 11, 5 | p['MAP_FILE_COPY']),
        ('MISS', 3, 0x14002, 3, anon, 0, 1),
        ('UNMAP', 2, 0x14000, 0x2000),
    ]
    with mmap.mmap(-1, size) as arena:
        for i, pid in enumerate((11, 12, 12), 1):
            rec.pack_into(arena, rec.size * i, 1, i, pid, pid, 1, 1, 0, 0)

        def evaluate():
            rec.pack_into(arena, 0, p['MAGIC'], size, p['CLOSED'], 3, 0,
                          len(events), 0, 0)
            for i, (kind, *fields) in enumerate(events):
                rec.pack_into(arena, base + i * rec.size, p[kind], *fields,
                              *([0] * (7 - len(fields))))
            return p['audit'](arena)

        out = evaluate()
        assert out['ledger_valid'] and (out['H'], out['M'], out['S']) == (6, 12, 0), out
        assert out['totals']['anonymous_misses'] == 1
        assert out['totals']['fast_file_misses'] == 8
        assert out['totals']['copied_file_misses'] == 1
        assert out['file_tail'][0] == [7, 8, 0x5002, 3, 10]
        assert out['images'][2]['fork'] and not out['images'][3]['fork']
        assert out['images'][2]['code_write_deactivations'] == 1
        events.append(('MISS', 2, 0x14002, 3, r, 0, 1))
        out = evaluate()
        assert not out['ledger_valid'] and out['rate'] is None
        assert out['unknown'][0][:3] == [2, 'no-mapping', 0x14002]
        rec.pack_into(arena, 0, p['MAGIC'], size, p['CLOSED'], 3, 1, len(events), 0, 0)
        try:
            p['audit'](arena)
        except ValueError as e:
            assert 'exhausted' in str(e)
        else:
            raise AssertionError('accepted an exhausted recording')


if __name__ == '__main__':
    test(sys.argv[1])
    print('test-aot-v2-coverage-ledger: PASS')
