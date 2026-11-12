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
LOG = f"""
latc: compile timing source={SOURCE} plan_ms=10
latc: compile timing source={SOURCE} translation_shards_ms=30
latc: compile timing source={SOURCE} aot_prepare_ms=4 native_export_ms=20
latcd: timing compiler source={SOURCE} mode=initial status=ok wall_ms=100 maxrss_kib=1024 keys=10
latcd: timing compiler source={SOURCE} mode=incremental status=ok wall_ms=50 maxrss_kib=2048 keys=5
latcd: timing job source={SOURCE} mode=incremental status=ok wall_ms=75 accepted_sequence=2 compile_sequence=2 published_sequence=2 input_keys=20 delta_keys=5
latcd: timing zstd source={SOURCE} wall_ms=7 raw=1000 file=200
latcd: timing sync source={SOURCE} wall_ms=3
latcd: timing job source={OTHER} mode=failed status=failed wall_ms=9 accepted_sequence=3 compile_sequence=3 published_sequence=0 input_keys=-1 delta_keys=-1
latc: discovery plan complete required=30 static=20 shards=2 frontier=0
"""

with tempfile.NamedTemporaryFile("w", encoding="utf-8") as stream:
    stream.write(LOG)
    stream.flush()
    result = MODULE.summarize(MODULE.parse(stream.name))

source = result["sources"][SOURCE]
assert source["compiler_runs"] == 2
assert source["duplicate_compiler_runs"] == 1
assert source["compiler_wall_ms"] == 150
assert source["maxrss_kib"] == 2048
assert source["input_keys"] == 20
assert source["delta_keys"] == 5
assert source["phases_ms"]["plan"]["sum"] == 10
assert source["phases_ms"]["translation_shards"]["sum"] == 30
assert source["phases_ms"]["aot_prepare"]["sum"] == 4
assert source["phases_ms"]["native_export"]["sum"] == 20
assert source["zstd_wall_ms"] == 7
assert source["sync_wall_ms"] == 3
assert result["sources"][OTHER]["job_failures"] == 1
assert result["discovery"]["latest"] == {
    "required_tb": 30,
    "static_tb": 20,
    "shards": 2,
    "frontier_tb": 0,
}

print("test-cache-generation-timing: PASS")
