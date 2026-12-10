#!/bin/sh
set -eu

module=0
static_tbset=0
defer_inspect=0
while :; do
    case "${1:-}" in
        --module) module=1; shift ;;
        --static-tbset) static_tbset=1; shift ;;
        --defer-inspect) defer_inspect=1; shift ;;
        *) break ;;
    esac
done
if [ "$#" -lt 4 ] || [ "$#" -gt 5 ]; then
    echo "usage: $0 [--module] [--static-tbset] LATC RUNNER X86_GUEST OUTPUT [TBSET]" >&2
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
tbset=${5:-}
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

unset LATC_NATIVE_STATIC_CHECK
if [ "$module" -eq 1 ] && [ -z "${LATC_TBSET_SELECTION+x}" ]; then
    export LATC_TBSET_SELECTION=bounded
fi
if [ "$module" -eq 1 ] && [ -z "${LATC_TBSET_CLOSURE_LIMIT+x}" ]; then
    export LATC_TBSET_CLOSURE_LIMIT=20000
fi
if [ -z "$tbset" ] || [ "$static_tbset" -eq 1 ] ||
   [ "${LATC_TBSET_SELECTION:-}" = exact-static ]; then
    export LATC_NATIVE_STATIC_CHECK=1
fi

case "$output" in
    /*) ;;
    *) output="$(pwd)/$output" ;;
esac
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-native.XXXXXX")
sealed_pid=
validator_pid=
private_guest=0
direct_pack=0
cancel_supervisor()
{
    if [ -n "$sealed_pid" ]; then
        kill "$sealed_pid" 2>/dev/null || :
        wait "$sealed_pid" || :
        sealed_pid=
        rm -f -- "$work/sealed.sock"
    fi
}
cleanup()
{
    if [ -n "$validator_pid" ]; then
        kill "$validator_pid" 2>/dev/null || :
        wait "$validator_pid" || :
    fi
    cancel_supervisor
    rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

merge_native()
{
    if [ "$private_guest" -eq 1 ]; then
        "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
            merge-native "$1" "$2" "$4"
    else
        "$latc" merge-native "$@"
    fi
}

stop_supervisor()
{
    "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" || return $?
    local rc=0
    wait "$sealed_pid" || rc=$?
    sealed_pid=
    return "$rc"
}

missing="$work/missing.tbset"
rm -f "$output"
if [ "$module" -eq 1 ]; then
    export LATC_NATIVE_ALLOW_MISSING=1
else
    unset LATC_NATIVE_ALLOW_MISSING
fi
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
compile_part()
(
    part=$1
    image=$2
    directory=$3
    mkdir "$directory"
    missing=$directory/missing.tbset
    if [ -n "${LATC_SHARED_STAGE1_BUNDLE:-}" ]; then
        export LATC_BUNDLE_TBSET=$part
    else
        unset LATC_BUNDLE_TBSET
    fi
    status=0
    if [ -n "$sealed_pid" ]; then
        "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
            "$directory/home" "$part" "$image" "$missing" "$LATC_TBSET_SELECTION" \
            >/dev/null || status=$?
    else
        LATC_NATIVE_IMAGE_OUT="$image" LATC_NATIVE_MISSING_OUT="$missing" \
            "$script_dir/compile-aot.sh" "$latc" "$runner" "$guest" \
            "$directory/compile-bundle" "$part" >/dev/null || status=$?
    fi
    if [ "$status" -eq 0 ]; then
        test -s "$image" || exit 1
        if [ "$direct_pack" -eq 1 ]; then
            read -r packed <"$work/packed-count"
            mv "$image" "$work/shard-$packed.native"
            printf '%s\n' "$((packed + 1))" >"$work/packed-count"
        fi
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
        if [ "$direct_pack" -eq 1 ]; then exit 0; fi
        merge_native "$directory/left.native" \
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

if [ "$module" -eq 1 ] && [ -z "$tbset" ]; then
    static_tbset=1
    tbset=$work/static.tbset
    "$latc" emit-static-tbset "$guest" -o "$tbset" >/dev/null
    report_timing emit_static_tbset
fi
status=0
exact_plan=0
case "${LATC_TBSET_SELECTION:-}" in
    exact) planned=0 ;;
    exact-static)
        planned=0
        if [ -n "${LATC_DIRECT_PACK_SOURCES:-}" ] &&
           [ -n "${LATC_TRUSTED_SOURCE_BLAKE3_256:-}" ] &&
           [ "${LATC_STAGE1_CFG_MODE:-ranges}" = ranges ] &&
           [ "${LATC_REUSE_STAGE1_BUNDLE:-1}" = 1 ] &&
           [ "${LATC_EXPERIMENT_SEALED_STAGE1:-1}" = 1 ]; then
            planned=$module
            exact_plan=$module
            static_tbset=1
        fi
        ;;
    *) planned=$module ;;
esac
if [ "$planned" -eq 1 ]; then
    plan=${LATC_NATIVE_PLAN_DIRECTORY:-$work/plan}
    plan_prepared=0
    set --
    case "${LATC_WRITE_PLAN_CFG:-0}" in
        0) ;;
        1)
            plan_config=${LATC_SINGLE_GEN_CONFIG_VERIFY:-}
            if [ -z "$plan_config" ]; then
                plan_config=$plan.config
                mkdir -m 700 "$work/config-home"
                case "$guest" in /*) query_source=$guest ;; *) query_source=$PWD/$guest ;; esac
                ln -s "$query_source" "$work/x86-guest"
                # Query the same runner, export settings and guest basename as the shards.
                HOME="$work/config-home" LATX_AOT=1 LATX_AOT_V2=0 LATX_AOT_V2_AUTOSTART=0 \
                    LATC_EMIT_AOT=1 "$runner" --latc-translation-config-out "$plan_config" \
                    "$work/x86-guest" >/dev/null
                chmod 0400 "$plan_config"
                export LATC_PLAN_CONFIG_VERIFY=$plan_config
            fi
            set -- --translation-config "$plan_config"
            report_timing plan_config
            ;;
        *) echo 'latc: invalid LATC_WRITE_PLAN_CFG' >&2; exit 2 ;;
    esac
    if [ "$static_tbset" -eq 1 ]; then set -- "$@" --static; fi
    plan_batch_size=${LATC_TBPLAN_BATCH_SIZE:-262144}
    case "$plan_batch_size" in
        ''|*[!0-9]*) echo 'latc: invalid LATC_TBPLAN_BATCH_SIZE' >&2; exit 2 ;;
    esac
    if [ -n "${LATC_OFFLINE_PREPARED_PLAN:-}" ] && [ "$static_tbset" -eq 0 ] &&
       [ "${LATC_SINGLE_GEN_STATIC_REQUESTS:-0}" = 1 ] &&
       [ "${LATC_WRITE_PLAN_CFG:-0}" = 1 ]; then
        if [ "${LATC_OFFLINE_STAGE1_OVERLAP:-0}" = 1 ] &&
           [ "${LATC_SHARD_SCHEDULE:-}" = overlap ] &&
           [ "${LATC_REUSE_STAGE1_BUNDLE:-1}" = 1 ] &&
           [ "${LATC_STAGE1_CFG_MODE:-ranges}" = ranges ] &&
           [ "${LATC_EXPERIMENT_SEALED_STAGE1:-1}" = 1 ] &&
           [ -n "${LATC_TRUSTED_SOURCE_BLAKE3_256:-}" ] &&
           [ -n "${LATC_SINGLE_GEN_CONFIG_VERIFY:-}" ] &&
           [ -n "${LATC_DIRECT_PACK_SOURCES:-}" ] &&
           [ -z "${LATC_NATIVE_BASE_MODULE:-}" ]; then
            # No shard starts until both the full plan and sealed guest are verified.
            (
                exec "$latc" list-offline-tbplan "$guest" "$tbset" \
                    "$LATC_OFFLINE_PREPARED_PLAN" "$plan_config"
            ) >"$work/parts" &
            validator_pid=$!
            shared_stage1=$work/stage1.la64
            if "$latc" compile "$guest" -o "$shared_stage1" --runner "$runner" \
                    --ranges-only >/dev/null; then
                LATC_STAGE1_PRIVATE_NATIVE=1 LATC_STAGE1_PACK_COMPILER="$latc" \
                    LATC_STAGE1_PACK_GUEST="$guest" LATC_STAGE1_PACK_TBSET="$tbset" \
                    LATC_STAGE1_PACK_PLAN="$LATC_OFFLINE_PREPARED_PLAN" \
                    "$shared_stage1" --latc-sealed-stage1-supervise "$work" "$$" \
                    </dev/null >/dev/null &
                sealed_pid=$!
            else
                rm -f -- "$shared_stage1"
            fi
            if wait "$validator_pid"; then plan_prepared=1; fi
            validator_pid=
            if [ "$plan_prepared" -eq 0 ] || { [ -n "$sealed_pid" ] &&
                 ! "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" ready >/dev/null; }; then
                cancel_supervisor
                rm -f -- "$shared_stage1"
            elif [ -n "$sealed_pid" ]; then
                echo "latc: sealed Stage1 overlapped offline plan validation source=$timing_source" >&2
            fi
        elif "$latc" list-offline-tbplan "$guest" "$tbset" "$LATC_OFFLINE_PREPARED_PLAN" \
                "$plan_config" >"$work/parts"; then
            plan_prepared=1
        fi
    fi
    if [ "$plan_prepared" -eq 1 ]; then
        : >"$plan.prepared"
        plan=$LATC_OFFLINE_PREPARED_PLAN
        echo "latc: using offline plan source=$timing_source" >&2
    else
        "$latc" plan-tbset "$guest" "$tbset" "$plan" "$@" \
            --batch-size "$plan_batch_size"
        "$latc" list-tbplan "$guest" "$plan" >"$work/parts"
    fi
    report_timing plan
    index=0
    paired=${LATC_NATIVE_BASE_MODULE:-}
    if [ -n "$paired" ] && [ -z "${LATC_NATIVE_BASE:-}" ]; then
        echo 'latc: base module requires paired native image' >&2
        exit 1
    fi
    if [ -n "$paired" ]; then
        "$latc" validate-native-base "$paired" "$LATC_NATIVE_BASE"
    fi
    report_timing plan_prepare
    case "${LATC_REUSE_STAGE1_BUNDLE:-1}" in
        0) ;;
        1)
            shared_stage1=$work/stage1.la64
            case "${LATC_STAGE1_CFG_MODE:-ranges}" in
                full) set -- ;;
                ranges) set -- --ranges-only ;;
                *) echo 'latc: invalid LATC_STAGE1_CFG_MODE' >&2; exit 2 ;;
            esac
            if [ "$timing" -eq 1 ]; then
                echo "latc: shared Stage1 source=$timing_source mode=${LATC_STAGE1_CFG_MODE:-ranges} pid=$$" >&2
            fi
            if [ -z "$sealed_pid" ]; then
                "$latc" compile "$guest" -o "$shared_stage1" --runner "$runner" \
                    "$@" >/dev/null
            fi
            report_timing stage1_bundle
            export LATC_SHARED_STAGE1_BUNDLE=$shared_stage1
            if [ "${LATC_EXPERIMENT_SEALED_STAGE1:-1}" = 1 ] &&
               [ "${LATC_STAGE1_CFG_MODE:-ranges}" = ranges ] &&
               [ -n "${LATC_TRUSTED_SOURCE_BLAKE3_256:-}" ]; then
                if [ -n "${LATC_SINGLE_GEN_CONFIG_VERIFY:-}" ] && [ -z "$paired" ]; then
                    private_guest=1
                fi
                if [ "$private_guest" -eq 1 ] && [ -n "${LATC_DIRECT_PACK_SOURCES:-}" ]; then
                    direct_pack=1
                    printf '0\n' >"$work/packed-count"
                    export LATC_STAGE1_PACK_COMPILER="$latc" LATC_STAGE1_PACK_GUEST="$guest"
                    export LATC_STAGE1_PACK_TBSET="$tbset"
                    if [ "$exact_plan" -eq 1 ]; then
                        unset LATC_STAGE1_PACK_PLAN
                    else
                        export LATC_STAGE1_PACK_PLAN="$plan"
                    fi
                fi
                if [ -z "$sealed_pid" ]; then
                    LATC_STAGE1_PRIVATE_NATIVE=$private_guest \
                        "$shared_stage1" --latc-sealed-stage1-supervise "$work" "$$" \
                        </dev/null >/dev/null &
                    sealed_pid=$!
                fi
            fi
            ;;
        *)
            echo 'latc: invalid LATC_REUSE_STAGE1_BUNDLE' >&2
            exit 2
            ;;
    esac
    shard_compile_ns=0
    shard_merge_ns=0
    overlap_done=0
    shard_mode=serial
    if [ "$plan_prepared" -eq 1 ] &&
       [ "${LATC_AOT_THREADS:-1}" -gt 1 ] &&
       { [ "${LATC_AOT_THREADS:-1}" = "$(getconf _NPROCESSORS_ONLN)" ] ||
         [ "${LATC_SHARD_SCHEDULE:-}" = overlap ]; }; then
        shard_mode=direct
    fi
    if [ "$direct_pack" -eq 1 ] &&
       { [ "$shard_mode" = direct ] || [ "${LATC_NATIVE_SHARD_MEMORY:-1}" != 0 ]; }; then
        if [ "$timing" -eq 1 ]; then shard_start=$(date +%s%N); fi
        "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
            compile-shards "$plan" "$shard_mode" >/dev/null || status=$?
        if [ "$timing" -eq 1 ]; then
            shard_translated=$(date +%s%N)
            shard_compile_ns=$((shard_translated - shard_start))
        fi
        if [ "$status" -eq 76 ] && [ "$shard_mode" = serial ]; then
            status=0
        elif [ "$status" -eq 75 ]; then
            # Keep the established recursive splitting path on exhaustion.
            rm -rf -- "$work"/part-* "$work"/shard-*.native
            status=0
        else
            overlap_done=1
            index=$(wc -l <"$work/parts")
            printf '%s\n' "$index" >"$work/packed-count"
        fi
    fi
    while [ "$overlap_done" -eq 0 ] && read -r mode name; do
        case "$mode" in exact|exact-static) ;; *) exit 1 ;; esac
        case "$name" in required-*.tbset|static-*.tbset) ;; *) exit 1 ;; esac
        image=$work/part.native
        part=$plan/$name
        if [ -n "$paired" ]; then
            delta=$work/delta-$index.tbset
            "$latc" missing-module-tbset "$paired" "$part" -o "$delta" \
                >"$work/delta-count"
            count=$(sed -n 's/^missing_tb_keys=//p' "$work/delta-count")
            case "$count" in ''|*[!0-9]*) exit 1 ;; esac
            printf '%s %s %s\n' "$mode" "$name" "$count" >>"$plan/consumed-deltas.log"
            if [ "$count" -eq 0 ]; then
                rm -f "$delta"
                index=$((index + 1))
                continue
            fi
            part=$delta
        fi
        if [ "$timing" -eq 1 ]; then shard_start=$(date +%s%N); fi
        (
            export LATC_TBSET_SELECTION=$mode
            unset LATC_NATIVE_STATIC_CHECK
            if [ "$mode" = exact-static ]; then export LATC_NATIVE_STATIC_CHECK=1; fi
            compile_part "$part" "$image" "$work/part-$index"
        ) || { status=$?; break; }
        if [ "$timing" -eq 1 ]; then
            shard_translated=$(date +%s%N)
            shard_compile_ns=$((shard_compile_ns + shard_translated - shard_start))
        fi
        if [ -n "$paired" ]; then rm -f "$part"; fi
        if [ "$direct_pack" -eq 1 ]; then
            index=$((index + 1))
            continue
        fi
        level=0
        while [ -f "$work/level-$level.native" ]; do
            merge_native "$work/level-$level.native" "$image" \
                -o "$work/merge.native" || { status=$?; break; }
            rm -f "$work/level-$level.native" "$image"
            mv "$work/merge.native" "$image"
            level=$((level + 1))
        done
        if [ "$status" -ne 0 ]; then break; fi
        mv "$image" "$work/level-$level.native"
        if [ "$timing" -eq 1 ]; then
            shard_merged=$(date +%s%N)
            shard_merge_ns=$((shard_merge_ns + shard_merged - shard_translated))
        fi
        index=$((index + 1))
    done <"$work/parts"
    if [ "$status" -eq 0 ] && [ -n "$sealed_pid" ] && [ "$private_guest" -eq 0 ]; then
        stop_supervisor || status=$?
    fi
    report_timing translation_shards
    if [ "$timing" -eq 1 ]; then
        echo "latc: compile timing source=$timing_source shard_compile_ms=$((shard_compile_ns / 1000000)) shard_merge_ms=$((shard_merge_ns / 1000000))" >&2
    fi
    if [ "$direct_pack" -eq 1 ]; then
        read -r packed <"$work/packed-count"
        if [ "$status" -eq 0 ]; then
            "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
                emit-module-sources "$packed" "$LATC_DIRECT_PACK_SOURCES" \
                >/dev/null || status=$?
        fi
        if [ "$status" -eq 0 ]; then stop_supervisor || status=$?; fi
        if [ "$status" -eq 0 ]; then echo "latc: direct pack shards=$packed" >&2; fi
        report_timing native_shard_pack
        exit "$status"
    fi
    merged_output=$output
    if [ "$private_guest" -eq 1 ]; then merged_output=$work/combined.native; fi
    materialized=0
    if [ "$status" -eq 0 ]; then
        set -- "$work"/level-*.native
        for image do
            shift
            test -f "$image" || continue
            if [ ! -f "$merged_output" ]; then mv "$image" "$merged_output"; continue; fi
            if [ "$private_guest" -eq 1 ] && [ "$#" -eq 0 ]; then
                "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
                    merge-materialize-native "$image" "$merged_output" \
                    "$work/materialized.native" || { status=$?; break; }
                rm -f "$image" "$merged_output"
                materialized=1
                break
            fi
            merge_native "$image" "$merged_output" -o "$work/final.native" || { status=$?; break; }
            rm -f "$image" "$merged_output"
            mv "$work/final.native" "$merged_output"
        done
        if [ "$status" -eq 0 ] && [ -n "$paired" ]; then
            if [ -f "$output" ]; then
                "$latc" merge-native "$LATC_NATIVE_BASE" "$output" \
                    -o "$work/paired.native" || status=$?
                if [ "$status" -eq 0 ]; then
                    rm -f "$output"
                    mv "$work/paired.native" "$output"
                fi
            else
                cp "$LATC_NATIVE_BASE" "$output" || status=$?
            fi
        fi
    fi
    if [ "$materialized" -eq 1 ]; then
        report_timing native_merge_materialize
    else
        report_timing native_merge
    fi
    if [ "$status" -eq 0 ] && [ "$private_guest" -eq 1 ]; then
        if [ "$materialized" -eq 0 ]; then
            "$shared_stage1" --latc-sealed-stage1-request "$work" "$sealed_pid" \
                materialize-native "$merged_output" "$work/materialized.native" || status=$?
        fi
        if [ "$status" -eq 0 ]; then stop_supervisor || status=$?; fi
        if [ "$status" -eq 0 ]; then
            rm -f "$merged_output"
            mv "$work/materialized.native" "$output"
        fi
        if [ "$materialized" -eq 1 ]; then
            report_timing native_finalize
        else
            report_timing native_materialize
        fi
    fi
else
    compile_part "$tbset" "$output" "$work/root" || status=$?
    report_timing native_compile
fi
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
