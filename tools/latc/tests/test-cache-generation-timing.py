#!/usr/bin/env python3
"""Check parsing and aggregation of cache-generation timing records."""

import importlib.util
from pathlib import Path
import tempfile


SCRIPT = Path(__file__).parents[1] / "scripts/summarize-cache-generation-timing.py"
SPEC = importlib.util.spec_from_file_location("cache_timing", SCRIPT)
MODULE = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(MODULE)

SOURCE = "a" * 64
OTHER = "b" * 64
EDGE = "c" * 64
BAD = "d" * 64
LOG = f"""
latc: compile timing source={SOURCE} plan_ms=10
latc: compile timing source={SOURCE} translation_shards_ms=30
latc: compile timing source={SOURCE} aot_prepare_ms=4 native_export_ms=20
latcd: timing compiler source={SOURCE} mode=initial status=ok wall_ms=100 maxrss_kib=1024 keys=10 threads=4
latcd: timing compiler source={SOURCE} mode=incremental status=ok wall_ms=50 maxrss_kib=2048 keys=5 threads=4
latcd: timing job source={SOURCE} mode=incremental status=ok wall_ms=75 accepted_sequence=2 compile_sequence=2 published_sequence=2 input_keys=20 delta_keys=5 source_bytes=4096 batch=1 exclusive=0 work_score=8192 arrival_us=100 eligible_us=200 run_start_us=350 publish_start_us=400 publish_finish_us=460 finished_us=470 request_to_run_ms=0 queue_wait_ms=0 run_ms=1 publish_ms=1 total_ms=1 pipeline_runs=2 initial_runs=1 incremental_runs=1 zero_delta_runs=0 compiler_attempts=1 compile_retries=0 full_fallbacks=0 covered_fallbacks=0 dirty_merges=2 dirty_requeues=1
latcd: timing scheduler event=start source={SOURCE} worker=0 batch=1 exclusive=0 work_score=8192 queue_wait_ms=0
latcd: timing zstd source={SOURCE} wall_ms=7 raw=1000 file=200
latcd: timing sync source={SOURCE} wall_ms=3
latcd: timing sync_phase source={SOURCE} sequence=2 phase=module_fsync wall_ms=2
latcd: timing sync_phase source={SOURCE} sequence=2 phase=native_fsync wall_ms=3
latcd: timing sync_phase source={SOURCE} sequence=2 phase=tbset_fsync wall_ms=1
latcd: timing sync_phase source={SOURCE} sequence=2 phase=manifest_fsync wall_ms=1
latcd: timing publish_phase source={SOURCE} sequence=2 phase=manifest_rename wall_ms=1
latcd: timing session event=close session=0000000000000001 participants=0 close_delay_ms=1 monotonic_us=1000
latcd: timing deferred event=ready source={SOURCE} session=0000000000000001 monotonic_us=1100
latcd: timing flush event=request request=9 operation=3 targets=1 accepted_sequence=2 monotonic_us=1200
latcd: timing flush event=complete request=9 status=0 all_published=1 published_sequence=2 wall_ms=2 monotonic_us=1202
latcd: timing current event=published source={SOURCE} sequence=2 wall_ms=3 monotonic_us=1203
latcd: timing single_generation event=ignore source={SOURCE} request=9 sequence=2 keys=4
latcd: timing job source={OTHER} mode=failed status=failed wall_ms=9 accepted_sequence=3 compile_sequence=3 published_sequence=0 input_keys=-1 delta_keys=-1
latc: AOT worker 0 tbs=4 relocations=2
latc: AOT worker 1 tbs=3 relocations=1
latc: discovery plan complete required=30 static=20 shards=2 frontier=0
"""

RUNNER_LOG = f"""
latx: AOT v2 runtime stats direct_targets=10 compiler_submissions=4 compiler_submission_failures=0 compiler_submission_duplicates=1 compiler_submission_throttled=0 jit_fallbacks=2 file_dispatch_misses=3 nonfile_dispatch_misses=0
latx: AOT v2 session event=exit session=0000000000000001 participant=0000000000000002 wall_ms=5 monotonic_us=5000
"""

EDGE_LOG = f"""
not a timing record
latcd: timing compiler source={BAD[:-1]} mode=initial status=ok wall_ms=1 maxrss_kib=1 keys=1
latcd: timing compiler source={BAD} mode=initial status=ok wall_ms=invalid maxrss_kib=1 keys=1
latcd: timing job source={EDGE} mode=initial status=ok wall_ms=10 accepted_sequence=1 compile_sequence=1 published_sequence=1 input_keys=2 delta_keys=2 queue_wait_ms=invalid
latcd: timing job source={EDGE} mode=incremental status=failed wall_ms=7 accepted_sequence=2 compile_sequence=2 published_sequence=0 input_keys=3 delta_keys=1
latcd: timing sync_phase source={EDGE} sequence=1 phase=cache_dir_fsync wall_ms=4
latcd: timing current event=durable source={EDGE} sequence=1
"""

with tempfile.NamedTemporaryFile("w", encoding="utf-8") as stream:
    stream.write(LOG)
    stream.flush()
    result = MODULE.summarize(MODULE.parse(stream.name))

source = result["sources"][SOURCE]
assert source["compiler_runs"] == 2
assert source["duplicate_compiler_runs"] == 1
assert source["compiler_wall_ms"] == 150
assert source["compiler_threads"] == [4]
assert source["compiler_thread_observations"] == 2
assert source["maxrss_kib"] == 2048
assert source["input_keys"] == 20
assert source["delta_keys"] == 5
assert source["pipeline_executions"] == 1
assert source["request_to_run_ms"] == 0
assert source["publish_wall_ms"] == 1
assert source["total_wall_ms"] == 1
assert source["pipeline_runs_reported"] == 2
assert source["initial_runs_reported"] == 1
assert source["incremental_runs_reported"] == 1
assert source["zero_delta_runs_reported"] == 0
assert source["compiler_attempts_reported"] == 1
assert source["dirty_merges_reported"] == 2
assert source["dirty_requeues_reported"] == 1
assert source["source_bytes"] == 4096
assert source["batch_runs"] == 1
assert source["exclusive_runs"] == 0
assert source["work_score"] == 8192
assert source["duplicate_stage_runs"] == 1
assert source["phases_ms"]["plan"]["sum"] == 10
assert source["phases_ms"]["translation_shards"]["sum"] == 30
assert source["phases_ms"]["aot_prepare"]["sum"] == 4
assert source["phases_ms"]["native_export"]["sum"] == 20
assert source["zstd_wall_ms"] == 7
assert source["sync_wall_ms"] == 3
assert source["sync_phases_ms"]["module_fsync"]["sum"] == 2
assert source["sync_phases_ms"]["native_fsync"]["sum"] == 3
assert source["sync_phases_ms"]["tbset_fsync"]["sum"] == 1
assert source["sync_phases_ms"]["manifest_fsync"]["sum"] == 1
assert source["publish_phases_ms"]["manifest_rename"]["sum"] == 1
assert result["events"]["session"][0]["event"] == "close"
assert result["events"]["deferred"][0]["event"] == "ready"
assert result["events"]["flush"][0]["event"] == "request"
assert result["events"]["flush"][1]["event"] == "complete"
assert result["events"]["current"][0]["event"] == "published"
assert result["events"]["single_generation"][0]["event"] == "ignore"
assert result["events"]["scheduler"][0]["worker"] == "0"
assert result["workers"] == {"indices": {"0": 1, "1": 1}, "records": 2}
assert result["sources"][OTHER]["job_failures"] == 1
with tempfile.NamedTemporaryFile("w", encoding="utf-8") as stream:
    stream.write(RUNNER_LOG)
    stream.flush()
    runtime = MODULE.summarize_runner(MODULE.parse_runner(stream.name))
assert runtime["processes"] == 1
assert runtime["totals"]["compiler_submissions"] == 4
assert runtime["totals"]["jit_fallbacks"] == 2
assert runtime["exits"][0]["event"] == "exit"
with tempfile.NamedTemporaryFile("w", encoding="utf-8") as stream:
    stream.write(EDGE_LOG)
    stream.flush()
    edge = MODULE.summarize(MODULE.parse(stream.name))
assert BAD not in edge["sources"]
assert edge["sources"][EDGE]["job_runs"] == 2
assert edge["sources"][EDGE]["job_failures"] == 1
assert edge["sources"][EDGE]["queue_wait_ms"] == 0
assert edge["sources"][EDGE]["sync_phases_ms"]["cache_dir_fsync"]["sum"] == 4
assert edge["events"]["current"][0]["event"] == "durable"
assert result["discovery"]["latest"] == {
    "required_tb": 30,
    "static_tb": 20,
    "shards": 2,
    "frontier_tb": 0,
}

print("test-cache-generation-timing: PASS")
