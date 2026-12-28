#!/usr/bin/env python3
"""Summarize LATCD_COMPILE_TIMING source and phase records."""

import argparse
import json
import re
import statistics
import sys


ASSIGNMENT = re.compile(r"(?P<key>[a-z0-9_]+)=(?P<value>[^\s]+)")
COMPILER = re.compile(
    r"latcd: timing compiler source=(?P<source>[0-9a-f]{64}) "
    r"mode=(?P<mode>\S+) status=(?P<status>\S+) wall_ms=(?P<wall>-?\d+) "
    r"maxrss_kib=(?P<rss>\d+) keys=(?P<keys>-?\d+)"
    r"(?: threads=(?P<threads>\d+))?")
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
SYNC_PHASE = re.compile(
    r"latcd: timing sync_phase (?P<body>.*)")
PUBLISH_PHASE = re.compile(
    r"latcd: timing publish_phase (?P<body>.*)")
TIMING_EVENT = re.compile(
    r"latcd: timing "
    r"(?P<kind>session|deferred|flush|current|scheduler|single_generation)"
    r" (?P<body>.*)")
RUNTIME_STATS = re.compile(
    r"latx: AOT v2 runtime stats (?P<body>.*)")
RUNNER_EXIT = re.compile(
    r"latx: AOT v2 session event=exit (?P<body>.*)")
PHASE_PREFIX = re.compile(
    r"latc: compile timing source=(?P<source>[0-9a-f]{64}|unknown) ")
PHASE_FIELD = re.compile(r"(?P<phase>[a-z0-9_]+)_ms=(?P<wall>-?\d+)")
DISCOVERY = re.compile(
    r"latc: discovery plan complete required=(?P<required>\d+) "
    r"static=(?P<static>\d+) shards=(?P<shards>\d+) frontier=(?P<frontier>\d+)")
AOT_WORKER = re.compile(r"latc: AOT worker (?P<index>\d+) tbs=(?P<tbs>\d+)")


def assignments(text):
    return {match["key"]: match["value"]
            for match in ASSIGNMENT.finditer(text)}


def integer_assignment(values, key, default=None):
    value = values.get(key)
    if value is None:
        return default
    try:
        return int(value, 0)
    except ValueError:
        return default


def source_record(sources, source):
    return sources.setdefault(source, {
        "compiler": [],
        "jobs": [],
        "zstd": [],
        "sync": [],
        "sync_phases": {},
        "publish_phases": {},
        "phases": {},
    })


def append_phase(record, phase, value):
    record["phases"].setdefault(phase, []).append(value)


def parse(path):
    sources = {}
    discovery = []
    events = {"session": [], "deferred": [], "flush": [], "current": [],
              "scheduler": [], "single_generation": []}
    workers = {}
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
                    "threads": (int(match["threads"])
                                if match["threads"] is not None else None),
                })
                continue
            match = JOB.search(line)
            if match:
                rec = source_record(sources, match["source"])
                values = assignments(line[match.end():])
                job = {
                    "mode": match["mode"],
                    "status": match["status"],
                    "wall_ms": int(match["wall"]),
                    "accepted_sequence": int(match["accepted"]),
                    "compile_sequence": int(match["compile"]),
                    "published_sequence": int(match["published"]),
                    "input_keys": int(match["input"]),
                    "delta_keys": int(match["delta"]),
                }
                for field in (
                    "arrival_us", "eligible_us", "run_start_us",
                    "publish_start_us", "publish_finish_us", "finished_us",
                    "request_to_run_ms", "queue_wait_ms", "run_ms",
                    "publish_ms", "total_ms", "pipeline_runs",
                    "initial_runs", "incremental_runs", "zero_delta_runs",
                    "compiler_attempts", "compile_retries", "full_fallbacks",
                    "covered_fallbacks", "dirty_merges", "dirty_requeues",
                    "source_bytes", "batch", "exclusive", "work_score",
                ):
                    job[field] = integer_assignment(values, field)
                rec["jobs"].append(job)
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
            match = SYNC_PHASE.search(line)
            if match:
                values = assignments(match["body"])
                source = values.get("source")
                if source:
                    rec = source_record(sources, source)
                    phase = values.get("phase", "unknown")
                    rec["sync_phases"].setdefault(phase, []).append(
                        integer_assignment(values, "wall_ms", 0))
                continue
            match = PUBLISH_PHASE.search(line)
            if match:
                values = assignments(match["body"])
                source = values.get("source")
                if source:
                    rec = source_record(sources, source)
                    phase = values.get("phase", "unknown")
                    rec["publish_phases"].setdefault(phase, []).append(
                        integer_assignment(values, "wall_ms", 0))
                continue
            match = TIMING_EVENT.search(line)
            if match:
                event = assignments(match["body"])
                event["kind"] = match["kind"]
                events[match["kind"]].append(event)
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
                continue
            match = AOT_WORKER.search(line)
            if match:
                index = int(match["index"])
                workers[index] = workers.get(index, 0) + 1
    return {"sources": sources, "discovery": discovery, "events": events,
            "workers": workers}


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
            "compiler_threads": sorted({
                item["threads"] for item in compiler
                if item.get("threads") is not None
            }),
            "compiler_thread_observations": sum(
                item.get("threads") is not None for item in compiler),
            "maxrss_kib": max((item["maxrss_kib"] for item in compiler),
                              default=0),
            "job_runs": len(jobs),
            "job_failures": sum(item["status"] != "ok" for item in jobs),
            "job_wall_ms": sum(item["wall_ms"] for item in jobs),
            "pipeline_executions": len(jobs),
            "queue_wait_ms": sum(item.get("queue_wait_ms") or 0
                                 for item in jobs),
            "request_to_run_ms": sum(item.get("request_to_run_ms") or 0
                                     for item in jobs),
            "publish_wall_ms": sum(item.get("publish_ms") or 0
                                   for item in jobs),
            "total_wall_ms": sum(item.get("total_ms") or 0 for item in jobs),
            "pipeline_runs_reported": max(
                (item.get("pipeline_runs") or 0 for item in jobs), default=0),
            "initial_runs_reported": max(
                (item.get("initial_runs") or 0 for item in jobs), default=0),
            "incremental_runs_reported": max(
                (item.get("incremental_runs") or 0 for item in jobs), default=0),
            "zero_delta_runs_reported": max(
                (item.get("zero_delta_runs") or 0 for item in jobs), default=0),
            "compiler_attempts_reported": max(
                (item.get("compiler_attempts") or 0 for item in jobs), default=0),
            "compile_retries_reported": max(
                (item.get("compile_retries") or 0 for item in jobs), default=0),
            "full_fallbacks_reported": max(
                (item.get("full_fallbacks") or 0 for item in jobs), default=0),
            "covered_fallbacks_reported": max(
                (item.get("covered_fallbacks") or 0 for item in jobs), default=0),
            "dirty_merges_reported": max(
                (item.get("dirty_merges") or 0 for item in jobs), default=0),
            "dirty_requeues_reported": max(
                (item.get("dirty_requeues") or 0 for item in jobs), default=0),
            "source_bytes": max(
                (item.get("source_bytes") or 0 for item in jobs), default=0),
            "batch_runs": sum(bool(item.get("batch")) for item in jobs),
            "exclusive_runs": sum(
                bool(item.get("exclusive")) for item in jobs),
            "work_score": max(
                (item.get("work_score") or 0 for item in jobs), default=0),
            "input_keys": max((item["input_keys"] for item in jobs), default=0),
            "delta_keys": sum(item["delta_keys"] for item in jobs),
            "zstd_runs": len(rec["zstd"]),
            "zstd_wall_ms": sum(item["wall_ms"] for item in rec["zstd"]),
            "sync_runs": len(rec["sync"]),
            "sync_wall_ms": sum(item["wall_ms"] for item in rec["sync"]),
            "sync_phases_ms": {
                phase: {
                    "count": len(values),
                    "sum": sum(values),
                    "max": max(values),
                    "median": statistics.median(values),
                }
                for phase, values in sorted(rec["sync_phases"].items())
            },
            "publish_phases_ms": {
                phase: {
                    "count": len(values),
                    "sum": sum(values),
                    "max": max(values),
                    "median": statistics.median(values),
                }
                for phase, values in sorted(rec["publish_phases"].items())
            },
            "stage_runs": {
                phase: len(values)
                for phase, values in sorted(rec["phases"].items())
            },
            # Static/native shards legitimately repeat individual phase records.
            # Count only complete compiler-job repetitions for one pipeline.
            "duplicate_stage_runs": max(0, len(compiler) - len(jobs)),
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
        "events": parsed.get("events", {}),
        "workers": {
            "indices": {str(index): count
                        for index, count in sorted(parsed.get("workers", {}).items())},
            "records": sum(parsed.get("workers", {}).values()),
        },
        "sources": output,
    }


def parse_runner(path):
    stats = []
    exits = []
    with open(path, encoding="utf-8", errors="replace") as stream:
        for line in stream:
            match = RUNTIME_STATS.search(line)
            if match:
                values = assignments(match["body"])
                parsed = {}
                for key, value in values.items():
                    parsed[key] = integer_assignment(values, key, value)
                stats.append(parsed)
                continue
            match = RUNNER_EXIT.search(line)
            if match:
                event = assignments(match["body"])
                event["event"] = "exit"
                exits.append(event)
    return {"stats": stats, "exits": exits}


def summarize_runner(parsed):
    stats = parsed["stats"]
    fields = (
        "compiler_submissions", "compiler_submission_failures",
        "compiler_submission_duplicates", "compiler_submission_throttled",
        "jit_fallbacks", "file_dispatch_misses", "nonfile_dispatch_misses",
    )
    return {
        "processes": len(stats),
        "exits": parsed["exits"],
        "totals": {
            field: sum(item.get(field, 0) or 0 for item in stats)
            for field in fields
        },
        "stats": stats,
    }


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("log")
    parser.add_argument("runner_log", nargs="?")
    args = parser.parse_args()
    result = summarize(parse(args.log))
    if args.runner_log:
        result["runtime"] = summarize_runner(parse_runner(args.runner_log))
    json.dump(result, sys.stdout, indent=2, sort_keys=True)
    sys.stdout.write("\n")


if __name__ == "__main__":
    main()
