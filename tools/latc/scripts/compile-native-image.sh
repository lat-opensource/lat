#!/bin/sh
set -eu

module=0
defer_inspect=0
while :; do
    case "${1:-}" in
        --module) module=1; shift ;;
        --defer-inspect) defer_inspect=1; shift ;;
        *) break ;;
    esac
done
if [ "$#" -ne 5 ]; then
    echo "usage: $0 [--module] [--defer-inspect] LATC RUNNER X86_GUEST OUTPUT TBSET" >&2
    exit 2
fi
if [ "$defer_inspect" -eq 1 ] && [ "$module" -eq 0 ]; then
    echo "latc: --defer-inspect requires --module" >&2
    exit 2
fi

latc=$1
runner=$2
guest=$3
output=$4
tbset=$5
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

case "$output" in
    /*) ;;
    *) output="$(pwd)/$output" ;;
esac
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-native.XXXXXX")
cleanup()
{
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
rm -f "$output"
if [ "$module" -eq 1 ]; then
    export LATC_NATIVE_ALLOW_MISSING=1
else
    unset LATC_NATIVE_ALLOW_MISSING
fi
compile_part()
(
    part=$1
    image=$2
    directory=$3
    mkdir "$directory"
    missing=$directory/missing.tbset
    status=0
    LATC_NATIVE_IMAGE_OUT="$image" LATC_NATIVE_MISSING_OUT="$missing" \
        "$script_dir/compile-aot.sh" "$latc" "$runner" "$guest" \
        "$image" "$part" >/dev/null || status=$?
    if [ "$status" -eq 0 ]; then
        test -s "$image" || exit 1
        exit 0
    fi
    rm -f "$image"
    if [ "$module" -eq 1 ] && [ "$status" -eq 75 ]; then
        echo "latc: splitting exhausted native translation input" >&2
        "$latc" split-tbset "$part" "$directory/left.tbset" \
            "$directory/right.tbset" "$guest" || exit 1
        compile_part "$directory/left.tbset" "$directory/left.native" \
            "$directory/left" || exit 1
        compile_part "$directory/right.tbset" "$directory/right.native" \
            "$directory/right" || exit 1
        "$latc" merge-native "$directory/left.native" \
            "$directory/right.native" -o "$image" || exit 1
        rm -f "$directory/left.native" "$directory/right.native"
        exit 0
    fi
    if [ -s "$missing" ]; then
        missing_count=$(wc -l <"$missing")
        echo "latc: native compilation missing $missing_count static targets; first entries:" >&2
        sed -n '1,32p' "$missing" >&2
    else
        echo "latc: native compilation failed without static missing targets" >&2
    fi
    exit "$status"
)

status=0
compile_part "$tbset" "$output" "$work/root" || status=$?
report_timing native_compile
if [ "$status" -ne 0 ]; then
    rm -f "$output"
    exit "$status"
fi
if [ ! -s "$output" ]; then
    echo "latc: native compilation produced no image" >&2
    exit 1
fi
if [ "$module" -eq 0 ]; then
    "$latc" mark-native-x86 "$output"
fi
if [ "$defer_inspect" -eq 0 ]; then
    "$latc" inspect-native --json "$output"
    report_timing native_inspect
fi
if [ "$timing" -eq 1 ]; then
    timing_now=$(date +%s%N)
    echo "latc: compile timing source=$timing_source native_total_ms=$(((timing_now - timing_start) / 1000000))" >&2
fi
