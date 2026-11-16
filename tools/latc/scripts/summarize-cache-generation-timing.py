#!/usr/bin/env python3
"""Summarize LATCD_COMPILE_TIMING source and phase records."""

import argparse
import json
import re
import statistics
import sys


COMPILER = re.compile(
    r"latcd: timing compiler source=(?P<source>[0-9a-f]{64}) "
    r"mode=(?P<mode>\S+) status=(?P<status>\S+) wall_ms=(?P<wall>-?\d+) "
    r"maxrss_kib=(?P<rss>\d+) keys=(?P<keys>-?\d+)")
JOB = re.compile(
    r"latcd: timing job source=(?P<source>[0-9a-f]{64}) "
    r"mode=(?P<mode>\S+) status=(?P<status>\S+) wall_ms=(?P<wall>-?\d+) "
    r"accepted_sequence=(?P<accepted>\d+) compile_sequence=(?P<compile>\d+) "
    r"published_sequence=(?P<published>\d+) input_keys=(?P<input>-?\d+) "
    r"delta_keys=(?P<delta>-?\d+)")
ZSTD = re.compile(
    r"latcd: timing zstd source=(?P<source>[0-9a-f]{64}) "
    r"wall_ms=(?P<wall>-?\d+) raw=(?P<raw>\d+) file=(?P<file>\d+)")
SYNC = re.compile(
    r"latcd: timing sync source=(?P<source>[0-9a-f]{64}) "
    r"wall_ms=(?P<wall>-?\d+)")
PHASE_PREFIX = re.compile(
    r"latc: compile timing source=(?P<source>[0-9a-f]{64}|unknown) ")
PHASE_FIELD = re.compile(r"(?P<phase>[a-z0-9_]+)_ms=(?P<wall>-?\d+)")
DISCOVERY = re.compile(
    r"latc: discovery plan complete required=(?P<required>\d+) "
    r"static=(?P<static>\d+) shards=(?P<shards>\d+) frontier=(?P<frontier>\d+)")


def source_record(sources, source):
    return sources.setdefault(source, {
        "compiler": [],
        "jobs": [],
        "zstd": [],
        "sync": [],
        "phases": {},
    })


def append_phase(record, phase, value):
    record["phases"].setdefault(phase, []).append(value)


def parse(path):
    sources = {}
    discovery = []
    with open(path, encoding="utf-8", errors="replace") as stream:
        for line in stream:
            match = COMPILER.search(line)
            if match:
                rec = source_record(sources, match["source"])
                rec["compiler"].append({
                    "mode": match["mode"],
                    "status": match["status"],
                    "wall_ms": int(match["wall"]),
                    "maxrss_kib": int(match["rss"]),
                    "keys": int(match["keys"]),
                })
                continue
            match = JOB.search(line)
            if match:
                rec = source_record(sources, match["source"])
                rec["jobs"].append({
                    "mode": match["mode"],
                    "status": match["status"],
                    "wall_ms": int(match["wall"]),
                    "accepted_sequence": int(match["accepted"]),
                    "compile_sequence": int(match["compile"]),
                    "published_sequence": int(match["published"]),
                    "input_keys": int(match["input"]),
                    "delta_keys": int(match["delta"]),
                })
                continue
            match = ZSTD.search(line)
            if match:
                rec = source_record(sources, match["source"])
                rec["zstd"].append({
                    "wall_ms": int(match["wall"]),
                    "raw": int(match["raw"]),
                    "file": int(match["file"]),
                })
                continue
            match = SYNC.search(line)
            if match:
                rec = source_record(sources, match["source"])
                rec["sync"].append({"wall_ms": int(match["wall"])})
                continue
            prefix = PHASE_PREFIX.search(line)
            if prefix:
                rec = source_record(sources, prefix["source"])
                for field in PHASE_FIELD.finditer(line, prefix.end()):
                    append_phase(rec, field["phase"], int(field["wall"]))
                continue
            match = DISCOVERY.search(line)
            if match:
                discovery.append({
                    "required_tb": int(match["required"]),
                    "static_tb": int(match["static"]),
                    "shards": int(match["shards"]),
                    "frontier_tb": int(match["frontier"]),
                })
    return {"sources": sources, "discovery": discovery}


def summarize(parsed):
    sources = parsed["sources"]
    output = {}
    for source, rec in sorted(sources.items()):
        compiler = rec["compiler"]
        jobs = rec["jobs"]
        output[source] = {
            "compiler_runs": len(compiler),
            "duplicate_compiler_runs": max(0, len(compiler) - 1),
            "compiler_modes": sorted({item["mode"] for item in compiler}),
            "compiler_failures": sum(item["status"] != "ok" for item in compiler),
            "compiler_wall_ms": sum(item["wall_ms"] for item in compiler),
            "maxrss_kib": max((item["maxrss_kib"] for item in compiler),
                              default=0),
            "job_runs": len(jobs),
            "job_failures": sum(item["status"] != "ok" for item in jobs),
            "job_wall_ms": sum(item["wall_ms"] for item in jobs),
            "input_keys": max((item["input_keys"] for item in jobs), default=0),
            "delta_keys": sum(item["delta_keys"] for item in jobs),
            "zstd_runs": len(rec["zstd"]),
            "zstd_wall_ms": sum(item["wall_ms"] for item in rec["zstd"]),
            "sync_runs": len(rec["sync"]),
            "sync_wall_ms": sum(item["wall_ms"] for item in rec["sync"]),
            "phases_ms": {
                phase: {
                    "count": len(values),
                    "sum": sum(values),
                    "max": max(values),
                    "median": statistics.median(values),
                }
                for phase, values in sorted(rec["phases"].items())
            },
        }
    discovery = parsed["discovery"]
    return {
        "discovery": {
            "plans": discovery,
            "latest": discovery[-1] if discovery else None,
        },
        "sources": output,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    args = parser.parse_args()
    json.dump(summarize(parse(args.log)), sys.stdout, indent=2, sort_keys=True)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
