#!/usr/bin/env python3
"""Replay the opt-in runner's guest mappings and audit a closed window."""

import argparse
import json
import mmap
import struct
from bisect import bisect_right
from collections import Counter, defaultdict
from typing import NamedTuple


MAGIC = 0x4C4154434F563032
OPEN, CLOSED = 1, 2
MAX_THREADS = 4096
MAX_EVENTS = 1 << 22
RECORD = struct.Struct('<8Q')
EVENTS_OFFSET = RECORD.size * (1 + MAX_THREADS)
IMAGE, MAP, PROTECT, UNMAP, REMAP, MISS, WRITE, FAST_MISS = range(1, 9)
PAGE_EXEC, PAGE_VALID, PAGE_ANON = 4, 8, 128
MAP_FILE_COPY = 1 << 32


class Span(NamedTuple):
    start: int
    end: int
    offset: int
    dev: int
    ino: int
    prot: int
    generation: int
    file_copy: bool

    def clip(self, start, end):
        return self._replace(start=start, end=end,
                             offset=self.offset + start - self.start)


class Mappings:
    def __init__(self, spans=()):
        self.set(spans)

    def set(self, spans):
        self.spans = tuple(sorted(spans))
        self.starts = tuple(span.start for span in self.spans)

    def at(self, address):
        index = bisect_right(self.starts, address) - 1
        if index >= 0 and address < self.spans[index].end:
            return self.spans[index]
        return None

    def inside(self, start, end):
        return [s.clip(max(s.start, start), min(s.end, end)) for s in self.spans
                if s.start < end and s.end > start]

    def replace(self, start, end, replacement=()):
        kept = []
        for s in self.spans:
            if s.end <= start or s.start >= end:
                kept.append(s)
            else:
                if s.start < start:
                    kept.append(s.clip(s.start, start))
                if s.end > end:
                    kept.append(s.clip(end, s.end))
        self.set(kept + list(replacement))

    def protect(self, start, end, prot, generation):
        self.replace(start, end, [s._replace(prot=prot, generation=generation)
                                  for s in self.inside(start, end)])

    def remap(self, old, old_end, new, new_end, keep_old, prot, generation):
        source = self.inside(old, old_end)
        if not keep_old:
            self.replace(old, old_end)
        retained = min(old_end - old, new_end - new)
        dest = [s._replace(start=new + s.start - old,
                           end=new + min(s.end - old, retained),
                           prot=prot, generation=generation)
                for s in source if s.start - old < retained]
        if dest and dest[-1].end == new + retained and new_end > new + retained:
            dest.append(dest[-1].clip(new + retained, new_end))
        self.replace(new, new_end, dest)


def checked_end(start, length):
    if length == 0 or start + length >= 1 << 64:
        raise ValueError('invalid mapping extent')
    return start + length


def audit(buf, allow_open=False):
    if len(buf) < RECORD.size:
        raise ValueError('short coverage header')
    magic, size, window, count, overflow, total, errors, _ = RECORD.unpack_from(buf)
    if (magic != MAGIC or size != EVENTS_OFFSET + RECORD.size * MAX_EVENTS or
            size != len(buf) or count > MAX_THREADS or total > MAX_EVENTS or
            overflow or errors):
        raise ValueError('invalid, incomplete or exhausted coverage arena')
    if window != CLOSED and not (allow_open and window == OPEN):
        raise ValueError('coverage window was not closed')

    slots = defaultdict(Counter)
    for i in range(count):
        published, image, pid, tid, c, fast, legacy, _ = RECORD.unpack_from(
            buf, RECORD.size * (i + 1))
        if published != 1 or not 1 <= image <= i + 1 or not pid or not tid:
            raise ValueError('invalid thread slot {}'.format(i))
        slots[image].update(c_hits=c, fast_hits=fast, legacy_hits=legacy)

    def events():
        return struct.iter_unpack(RECORD.format,
                                  memoryview(buf)[EVENTS_OFFSET:
                                                  EVENTS_OFFSET + total * RECORD.size])

    checkpoints = defaultdict(set)
    for kind, _, previous, cursor, *_ in events():
        if kind == IMAGE and cursor:
            checkpoints[cursor - 1].add(previous)

    mappings, snapshots, images = {}, {}, {}
    totals = Counter()
    missing = Counter()
    tail = Counter()
    for idx, (kind, image, a, b, c, d, e, f) in enumerate(events()):
        for parent in checkpoints.get(idx, ()):
            if parent not in mappings:
                raise ValueError('fork precedes parent image')
            snapshots[idx, parent] = mappings[parent].spans
        gen = idx + 1
        if kind == IMAGE:
            if image not in slots or image in images or (a and a not in images):
                raise ValueError('invalid image {}'.format(image))
            if b and (b > gen or (b - 1, a) not in snapshots):
                raise ValueError('missing fork mapping snapshot')
            mappings[image] = Mappings(snapshots[b - 1, a] if b else ())
            images[image] = dict(previous=a, fork=bool(b), proc_pid=c,
                                 pidns_inode=d, monotonic_us=e)
            continue
        if image not in images:
            raise ValueError('event without registered image')
        m = mappings[image]
        if kind == MAP:
            end = checked_end(a, b)
            m.replace(a, end, [Span(a, end, c, d, e, f & 0xffffffff, gen,
                                    bool(f & MAP_FILE_COPY))])
        elif kind == PROTECT:
            m.protect(a, checked_end(a, b), c, gen)
        elif kind == UNMAP:
            m.replace(a, checked_end(a, b))
        elif kind == REMAP:
            m.remap(a, checked_end(a, b), c, checked_end(c, d), e, f, gen)
        elif kind == WRITE:
            slots[image]['code_write_deactivations'] += c
        elif kind in (MISS, FAST_MISS):
            span = m.at(a)
            fast = e if kind == FAST_MISS else f
            count = e if kind == FAST_MISS else e + fast
            if not count:
                continue
            if span is None:
                reason = 'no-mapping'
            elif not span.prot & PAGE_EXEC:
                reason = 'mapping-not-executable'
            elif c & (PAGE_EXEC | PAGE_VALID) != (PAGE_EXEC | PAGE_VALID):
                reason = 'runner-not-executable'
            elif ((not span.ino) != bool(c & PAGE_ANON) and
                  not (span.file_copy and span.ino and c & PAGE_ANON)):
                reason = 'provenance-disagrees'
            elif span.ino:
                slots[image]['file_misses'] += count
                slots[image]['fast_file_misses'] += fast
                if span.file_copy and c & PAGE_ANON:
                    slots[image]['copied_file_misses'] += count
                tail[span.dev, span.ino, span.offset + a - span.start, b] += count
                continue
            else:
                slots[image]['anonymous_misses'] += count
                slots[image]['fast_anonymous_misses'] += fast
                continue
            slots[image]['unknown_misses'] += count
            missing[image, reason, a, span.generation if span else 0] += count
        else:
            raise ValueError('unpublished or unknown event at {}'.format(idx))

    if slots.keys() != images.keys():
        raise ValueError('thread slots did not match the image ledger')
    for image, counters in slots.items():
        totals.update(counters)
        images[image].update(counters)
    hits = totals['c_hits'] + totals['fast_hits'] + totals['legacy_hits']
    # A range invalidation alone does not prove why a particular miss occurred.
    classified = hits + totals['file_misses']
    valid = classified != 0 and not missing and window == CLOSED
    reasons = Counter()
    for (_, reason, _, _), n in missing.items():
        reasons[reason] += n
    return dict(ledger_valid=valid, window=window, images=images, totals=totals,
                unknown_by_reason=reasons, event_slots=total,
                H=hits, M=totals['file_misses'], S=0,
                rate=hits / classified if valid else None,
                unknown=[[image, reason, pc, gen, n]
                         for (image, reason, pc, gen), n in missing.most_common(32)],
                file_tail=[[dev, ino, offset, flags, n]
                           for (dev, ino, offset, flags), n in tail.most_common(64)])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('arena')
    parser.add_argument('--allow-open', action='store_true',
                        help='show diagnostics for a quiesced fixture only')
    args = parser.parse_args()
    try:
        with open(args.arena, 'rb') as file, mmap.mmap(
                file.fileno(), 0, access=mmap.ACCESS_READ) as memory:
            summary = audit(memory, args.allow_open)
    except (OSError, ValueError) as error:
        parser.exit(1, 'coverage audit: {}\n'.format(error))
    print(json.dumps(summary, indent=2, sort_keys=True))
    return int(not (summary['ledger_valid'] or args.allow_open))


if __name__ == '__main__':
    raise SystemExit(main())
