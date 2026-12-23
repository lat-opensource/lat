#!/bin/sh
set -eu

if [ "$#" -ne 6 ]; then
    echo "usage: $0 LATC STATIC_RUNNER X86_GUEST RUNTIME_DIRECTORY OUTPUT TBSET" >&2
    exit 2
fi

latc=$1
runner=$2
guest=$3
runtime_dir=$4
output=$5
tbset=$6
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

script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
case "$output" in /*) ;; *) output="$(pwd)/$output";; esac
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-aot-v2-compile.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

native_base=${LATC_NATIVE_BASE:-}
full_tbset=$tbset
migration_compile_keys=
effective_config=
observed_tbset=
if [ "${LATC_NATIVE_MIGRATE_CONFIG:-0}" -eq 1 ]; then
    : "${LATC_NATIVE_BASE:?migration requires an old native image}"
    : "${LATC_AOT_V2_CONFIG_VERIFY:?migration requires a verified target configuration}"
    effective_config=$LATC_AOT_V2_CONFIG_VERIFY
    # Direct callers may still supply the complete set through exact packing.
    observed_tbset=${LATC_MIGRATION_TBSET:-${LATC_PACK_OBSERVED_TBSET:-}}
    : "${observed_tbset:?migration requires the complete observed key set}"
    migrated_base=$work/migrated-base.latnative
    migration_tbset=$work/migration-compile.tbset
    migration_plan=$work/migration-plan.out
    set -- "$latc" prepare-native-migration "$LATC_NATIVE_BASE" \
        "$effective_config" "$observed_tbset" \
        -o "$migrated_base" --compile-tbset "$migration_tbset"
    if [ -n "${LATC_MIGRATION_REPORT:-}" ]; then
        set -- "$@" --report "$LATC_MIGRATION_REPORT"
    fi
    migration_rc=0
    "$@" >"$migration_plan" 2>"$work/migration-plan.err" || migration_rc=$?
    if [ "$migration_rc" -eq 3 ]; then
        native_base=
        tbset=$full_tbset
        migration_compile_keys=full
    elif [ "$migration_rc" -ne 0 ]; then
        cat "$work/migration-plan.err" >&2
        exit "$migration_rc"
    else
        native_base=$migrated_base
        tbset=$migration_tbset
        migration_compile_keys=$(sed -n 's/.*compile_keys=\([0-9][0-9]*\).*/\1/p' \
            "$migration_plan" | tail -1)
        case $migration_compile_keys in
            ''|*[!0-9]*) echo "latc: cannot parse migration compile key count" >&2; exit 1 ;;
        esac
    fi
fi

native_image=
if [ -n "$native_base" ] && [ "$migration_compile_keys" = 0 ]; then
    native_image=$native_base
    report_timing native_image
else
    set -- --module
    if [ -z "${LATC_NATIVE_BASE:-}${LATC_NATIVE_BASE_MODULE:-}${LATC_NATIVE_OUTPUT:-}" ]; then
        # The job-private image goes straight to the validating module packer.
        set -- "$@" --defer-inspect
    fi
    set -- "$@" "$latc" "$runner" "$guest" "$work/module.latnative" "$tbset"
    "$script_dir/compile-native-image.sh" "$@" >/dev/null
    native_image=$work/module.latnative
    report_timing native_image
    if [ -n "$native_base" ]; then
        if [ "${LATC_NATIVE_MIGRATE_CONFIG:-0}" -eq 1 ]; then
            "$latc" merge-native-migrated "$LATC_NATIVE_BASE" \
                "$effective_config" "$observed_tbset" \
                "$native_base" "$native_image" -o "$work/merged.latnative" \
                >/dev/null
        else
            "$latc" merge-native "$native_base" "$native_image" \
                -o "$work/merged.latnative"
        fi
        native_image=$work/merged.latnative
    fi
    report_timing module_base_merge
fi
if [ -n "${LATC_NATIVE_BASE:-}" ] && [ -n "${LATC_PACK_OBSERVED_TBSET:-}" ]; then
    # The translation input contains only the new keys. Final layout needs
    # the complete set of observed entries from both generations.
    "$script_dir/link-aot-v2-module.sh" \
        "$latc" "$native_image" "$runtime_dir" "$output" \
        "$guest" "$LATC_PACK_OBSERVED_TBSET"
elif [ -n "${LATC_NATIVE_BASE:-}" ]; then
    "$script_dir/link-aot-v2-module.sh" "$latc" "$native_image" \
        "$runtime_dir" "$output"
else
    "$script_dir/link-aot-v2-module.sh" "$latc" "$native_image" \
        "$runtime_dir" "$output" "$guest" "$tbset"
fi
report_timing module_link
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
