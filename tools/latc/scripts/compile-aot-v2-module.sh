#!/bin/sh
set -eu

static_tbset=0
if [ "${1:-}" = "--static-tbset" ]; then
    static_tbset=1
    shift
fi
if [ "$#" -lt 5 ] || [ "$#" -gt 6 ]; then
    echo "usage: $0 [--static-tbset] LATC STATIC_RUNNER X86_GUEST RUNTIME_DIRECTORY OUTPUT [TBSET]" >&2
    exit 2
fi

latc=$1
runner=$2
guest=$3
runtime_dir=$4
output=$5
tbset=${6:-}
timing=${LATC_COMPILE_TIMING:-0}
timing_source=${LATC_TRUSTED_SOURCE_SHA256:-unknown}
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
if [ -z "${LATC_TBSET_SELECTION+x}" ]; then
    export LATC_TBSET_SELECTION=bounded
fi
if [ -z "${LATC_TBSET_CLOSURE_LIMIT+x}" ]; then
    export LATC_TBSET_CLOSURE_LIMIT=20000
fi
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
case "$output" in /*) ;; *) output="$(pwd)/$output";; esac
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-aot-v2-compile.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM
export LATC_NATIVE_PLAN_DIRECTORY=$work/plan

case "${LATC_REUSE_PLAN_CFG:-0}" in
    0) ;;
    1)
        if [ -z "${LATC_NATIVE_BASE:-}" ]; then
            if [ -z "$tbset" ] || [ "${LATC_WRITE_PLAN_CFG:-0}" -ne 1 ]; then
                echo 'latc: base CFG reuse requires a TB set and LATC_WRITE_PLAN_CFG=1' >&2
                exit 1
            fi
        else
            # Compatibility incrementals emit from native layout, without an ELF CFG.
            export LATC_WRITE_PLAN_CFG=0
        fi
        ;;
    *) echo 'latc: invalid LATC_REUSE_PLAN_CFG' >&2; exit 2 ;;
esac

if [ -n "$tbset" ]; then
    set -- --module
    if [ "$static_tbset" -eq 1 ]; then
        set -- "$@" --static-tbset
    fi
    "$script_dir/compile-native-image.sh" "$@" \
        "$latc" "$runner" "$guest" \
        "$work/module.latnative" "$tbset" >/dev/null
else
    "$script_dir/compile-native-image.sh" --module \
        "$latc" "$runner" "$guest" \
        "$work/module.latnative" >/dev/null
fi
native_image=$work/module.latnative
report_timing native_image
if [ -n "${LATC_NATIVE_BASE:-}" ] &&
   { [ -z "${LATC_NATIVE_BASE_MODULE:-}" ] || [ ! -d "$work/plan" ]; }; then
    "$latc" merge-native "$LATC_NATIVE_BASE" "$native_image" \
        -o "$work/merged.latnative"
    native_image=$work/merged.latnative
fi
report_timing module_base_merge
if [ -n "${LATC_NATIVE_BASE:-}" ]; then
    "$script_dir/link-aot-v2-module.sh" "$latc" "$native_image" \
        "$runtime_dir" "$output"
elif [ -n "$tbset" ]; then
    "$script_dir/link-aot-v2-module.sh" "$latc" "$native_image" \
        "$runtime_dir" "$output" "$guest" "$tbset"
else
    "$script_dir/link-aot-v2-module.sh" "$latc" "$native_image" \
        "$runtime_dir" "$output" "$guest"
fi
report_timing module_link
if [ -d "$work/plan" ]; then
    "$latc" validate-tbplan-module "$guest" "$work/plan" "$output" || {
        rm -f "$output"
        exit 1
    }
fi
report_timing plan_validate
if [ -n "${LATC_NATIVE_BASE_MODULE:-}" ]; then
    "$latc" validate-module-replacement "$LATC_NATIVE_BASE_MODULE" "$output" || {
        rm -f "$output"
        exit 1
    }
fi
report_timing replacement_validate
if [ -n "${LATC_NATIVE_OUTPUT:-}" ]; then
    cp "$native_image" "$LATC_NATIVE_OUTPUT"
fi
if [ "${LATC_SKIP_FINAL_INSPECT:-0}" -ne 1 ]; then
    "$latc" inspect-module --json "$output"
fi
report_timing module_inspect
if [ "$timing" -eq 1 ]; then
    timing_now=$(date +%s%N)
    echo "latc: compile timing source=$timing_source module_total_ms=$(((timing_now - timing_start) / 1000000))" >&2
fi
