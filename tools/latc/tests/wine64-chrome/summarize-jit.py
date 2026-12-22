#!/usr/bin/env python3
"""Summarize observed JIT publications, not lookup or dispatch misses."""

import argparse
from collections import Counter, defaultdict
import json
import re


PREFIX = b"latx: AOT v2 JIT generated "
EVENT = re.compile(PREFIX + rb"pid=([1-9][0-9]*) pc=0x([0-9a-f]+) "
                   rb"flags=0x([0-9a-f]+) kind=(elf|pe|anonymous|unclassified) "
                   rb"source=([0-9a-f]{64}|-) rva=0x([0-9a-f]+)\n")


def summarize(lines):
    processes = defaultdict(Counter)
    pe_keys = Counter()
    prefixed_records = 0
    for number, line in enumerate(lines, 1):
        start = line.find(PREFIX)
        if start < 0:
            continue
        event = EVENT.fullmatch(line, start)
        if not event:
            raise ValueError(f"malformed JIT record at line {number}")
        prefixed_records += start > 0
        pid, pc, flags, kind, source, rva = event.groups()
        if kind in (b"elf", b"pe"):
            if source == b"-" or int(rva, 16) > int(pc, 16):
                raise ValueError(f"invalid file attribution at line {number}")
        elif source != b"-" or int(rva, 16):
            raise ValueError(f"unexpected file attribution at line {number}")
        processes[int(pid)][kind.decode()] += 1
        if kind == b"pe":
            pe_keys[source.decode(), int(rva, 16), int(flags, 16)] += 1
    if not processes:
        raise ValueError("no JIT publication records")
    return {
        "observed_by_namespace_pid": dict(sorted(processes.items())),
        "records_after_other_log_text": prefixed_records,
        "pe_keys": [{"source_sha256": source, "rva": hex(rva), "flags": hex(flags),
                     "published": count}
                    for (source, rva, flags), count in sorted(pe_keys.items())],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace", type=argparse.FileType("rb"))
    args = parser.parse_args()
    try:
        print(json.dumps(summarize(args.trace)))
    except (OSError, ValueError) as error:
        parser.exit(1, f"JIT evidence incomplete: {error}\n")


if __name__ == "__main__":
    main()
