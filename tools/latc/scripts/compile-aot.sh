#!/bin/sh
set -eu

if [ "$#" -ne 5 ]; then
    echo "usage: $0 LATC STATIC_RUNNER X86_GUEST OUTPUT TBSET" >&2
    exit 2
fi

# LATC remains in the interface for existing callers; translation uses RUNNER.
runner=$2
guest=$3
output=$4
tbset=$5
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-aot.XXXXXX")

cleanup()
{
    rm -rf "$work"
}
trap cleanup EXIT HUP INT TERM

if [ -n "${LATC_SHARED_STAGE1_BUNDLE:-}" ]; then
    echo "latc: shared Stage1 bundles are no longer supported" >&2
    exit 1
fi

timing=${LATC_COMPILE_TIMING:-0}
timing_source=${LATC_TRUSTED_SOURCE_BLAKE3_256:-unknown}
if [ "$timing" -eq 1 ]; then
    timing_start=$(date +%s%N)
    timing_last=$timing_start
fi

report_timing()
{
    [ "$timing" -eq 1 ] || return 0
    timing_now=$(date +%s%N)
    echo "latc: compile timing source=$timing_source $1_ms=$(((timing_now - timing_last) / 1000000))" >&2
    timing_last=$timing_now
}

native_output=${LATC_NATIVE_IMAGE_OUT:-$output}
case "$native_output" in
    /*) ;;
    *) native_output="$(pwd)/$native_output" ;;
esac
rm -f "$native_output"

HOME="$work/home" "$runner" --latc-aot-v2-provider 1 \
    --source "$guest" --tbset "$tbset" --output "$native_output"
report_timing translate_export
if [ ! -s "$native_output" ]; then
    echo "latc: LAT did not produce a native image" >&2
    exit 1
fi
if [ "$timing" -eq 1 ]; then
    timing_now=$(date +%s%N)
    echo "latc: compile timing source=$timing_source total_ms=$(((timing_now - timing_start) / 1000000))" >&2
fi
