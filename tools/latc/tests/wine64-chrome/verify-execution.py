#!/usr/bin/env python3
"""Require native PE execution/return samples during each real-input phase."""

import argparse
from collections import Counter
import csv
import hashlib
import json
from pathlib import Path
import re

DISCOVER = re.compile(rb"discovered PE pid=(\d+) source=([0-9a-f]{64}) base=0x([0-9a-f]+).*mapping=0x([0-9a-f]+)-0x([0-9a-f]+)")
EXECUTE = re.compile(rb"PE execution (entered|returned) pid=(\d+) pc=0x([0-9a-f]+) rsp=0x[0-9a-f]+ host=0x([0-9a-f]+)")
REQUIRED = ("#name", "keyboard", "#apply", "#download", "download")


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for part in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(part)
    return value.hexdigest()


def phases(run, size):
    records = {}
    for line in (run / "execution-phases.jsonl").read_text().splitlines():
        row = json.loads(line)
        if row["name"] in records:
            raise ValueError("duplicate execution phase boundary")
        records[row["name"]] = row["offset"]
    intervals = {}
    for name in REQUIRED:
        begin, end = records[name + ":begin"], records[name + ":end"]
        if not 0 <= begin < end <= size:
            raise ValueError("invalid or empty execution phase: " + name)
        intervals[name] = begin, end
    return intervals


def native_maps(run, module):
    root = run / "post-action-state/live-state"
    module_path = module.resolve()
    result = {}
    with (root / "process-summary.tsv").open() as stream:
        for row in csv.DictReader(stream, delimiter="\t"):
            if row["role"] not in ("browser", "renderer", "gpu", "network"):
                continue
            ranges = []
            for line in (root / f"pid-{row['pid']}" / "maps").read_text().splitlines():
                fields = line.split(maxsplit=5)
                if len(fields) != 6 or "x" not in fields[1]:
                    continue
                if Path(fields[5]) != module_path:
                    continue
                start, end = (int(value, 16) for value in fields[0].split("-"))
                ranges.append((start, end))
            result[int(row["ns_pid"])] = row["role"], ranges
    return result


def verify(run, image, module):
    trace = run / "guest.stderr"
    intervals = phases(run, trace.stat().st_size)
    modules = native_maps(run, module)
    source = digest(image).encode()
    guest_ranges = {}
    pending = {name: Counter() for name in intervals}
    completed = {name: Counter() for name in intervals}
    offset = 0
    with trace.open("rb") as stream:
        for line in stream:
            start = offset
            offset += len(line)
            found = DISCOVER.search(line)
            if found and found[2] == source:
                pid = int(found[1])
                values = tuple(int(found[i], 16) for i in (3, 4, 5))
                guest_ranges.setdefault(pid, set()).add(values)
            event = EXECUTE.search(line)
            if not event:
                continue
            pid, pc, host = int(event[2]), int(event[3], 16), int(event[4], 16)
            if pid not in modules or not any(a <= host < b for a, b in modules[pid][1]):
                continue
            matches = [base for base, a, b in guest_ranges.get(pid, ()) if a <= pc < b]
            if len(set(matches)) != 1:
                continue
            key = pid, pc - matches[0], host
            for name, (begin, end) in intervals.items():
                if begin <= start and offset <= end:
                    if event[1] == b"entered":
                        pending[name][key] += 1
                    elif pending[name][key]:
                        pending[name][key] -= 1
                        completed[name][key] += 1
    report = {}
    for name, paired in completed.items():
        if not paired or not any(modules[key[0]][0] in ("browser", "renderer", "network") for key in paired):
            raise ValueError("no paired native image execution samples in " + name)
        roles = Counter()
        for key, count in paired.items():
            roles[modules[key[0]][0]] += count
        report[name] = {
            "paired_executions": sum(paired.values()),
            "distinct_entries": len(paired),
            "by_role": dict(roles),
            "samples": [{"pid":pid,"role":modules[pid][0],"rva":hex(rva),
                         "native_pc":hex(host),"paired":count}
                        for (pid, rva, host), count in paired.most_common(16)]
        }
    return {"image":str(image),"source_sha256":source.decode(),
            "module":str(module),"module_sha256":digest(module),"phases":report}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path)
    parser.add_argument("image", type=Path)
    parser.add_argument("module", type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.run, args.image, args.module), indent=2))


if __name__ == "__main__":
    main()
