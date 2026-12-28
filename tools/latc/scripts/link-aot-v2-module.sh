#!/bin/sh
set -eu

prepacked=0
if [ "${1:-}" = --prepacked ]; then
    prepacked=1
    shift
fi

if [ "$#" -lt 4 ] || [ "$#" -gt 6 ]; then
    echo "usage: $0 LATC NATIVE_IMAGE RUNTIME_DIRECTORY OUTPUT [X86_GUEST [TBSET]]" >&2
    exit 2
fi

latc=$1
native_image=$2
runtime_dir=$3
output=$4
guest=${5:-}
tbset=${6:-}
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

report_duration()
{
    [ "$timing" -eq 1 ] || return 0
    echo "latc: compile timing source=$timing_source $1_ms=$((($3 - $2) / 1000000))" >&2
}
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
include_dir=$(dirname "$script_dir")/aot-v2/include
case "$runtime_dir" in /*) ;; *) runtime_dir="$(pwd)/$runtime_dir";; esac
case "$output" in /*) ;; *) output="$(pwd)/$output";; esac
if [ "$prepacked" -eq 1 ]; then
    work=$native_image
else
    work=$(mktemp -d "${TMPDIR:-/tmp}/latc-aot-v2-link.XXXXXX")
    trap 'rm -rf "$work"' EXIT HUP INT TERM
fi

ram_object=
if [ "$prepacked" -eq 1 ] && [ "${LATC_RAM_LINK_OBJECT:-0}" = 1 ] &&
   [ "${LATC_SINGLE_GEN_STATIC_REQUESTS:-0}" = 1 ] &&
   [ -n "${LATC_SINGLE_GEN_PUBLISH_REQUESTS:-}" ]; then
    ram_limit=2147483648
    ram_dir=${LATC_RAM_LINK_DIRECTORY:-}
    if [ -n "$ram_dir" ]; then
        case "$ram_dir" in "$work"/ram-link.*/object) ;; *) exit 1 ;; esac
        test "$(findmnt -rn -M "$ram_dir" -o FSTYPE)" = ramfs
        ram_object=$ram_dir/module-text.o
    elif ! command -v flock >/dev/null || ! command -v unshare >/dev/null ||
         ! command -v prlimit >/dev/null || ! command -v findmnt >/dev/null; then
        echo 'latc: RAM link fallback=tools' >&2
    elif ! payload=$(stat -Lc %s -- "$work/text.bin" "$work/tbs.bin" \
             "$work/pc-maps.bin" "$work/guest-slots.bin" "$LATC_SINGLE_GEN_PUBLISH_REQUESTS") ||
         ! printf '%s\n' "$payload" | awk -v cap="$ram_limit" \
             '{ size += $1 } END { exit !(size <= cap - 16777216) }'; then
        # Leave space for assembler-generated sections and ELF metadata.
        echo 'latc: RAM link fallback=object_budget' >&2
    elif ram_dir=$(mktemp -d "$work/ram-link.XXXXXX"); then
        status=0
        (
            # Match the native supervisor's compiler-inode reservation. Keep
            # it inherited until the last assembler/linker consumer exits.
            exec 9<"$latc" || exit 1
            flock -n -E 75 9 || exit "$?"
            awk '$1=="MemAvailable:" {ok=($2>=6291456)} END {exit !ok}' /proc/meminfo || exit 76
            mkdir -- "$ram_dir/object" || exit 1
            unshare -Urm -- sh -c '
                dir=$1
                shift
                mount -t ramfs -o nodev,nosuid,noexec ramfs "$dir/object" || exit 1
                : >"$dir/started" || exit 1
                export LATC_RAM_LINK_DIRECTORY=$dir/object
                exec "$@"
            ' sh "$ram_dir" "$0" --prepacked "$@"
        ) || status=$?
        if [ -f "$ram_dir/started" ]; then
            rm -- "$ram_dir/started"
            rmdir -- "$ram_dir/object" "$ram_dir"
            exit "$status"
        fi
        if [ -d "$ram_dir/object" ]; then rmdir -- "$ram_dir/object"; fi
        rmdir -- "$ram_dir"
        case "$status" in
            75) echo 'latc: RAM link fallback=memory_slot_busy' >&2 ;;
            76) echo 'latc: RAM link fallback=memory_headroom' >&2 ;;
             *) echo 'latc: RAM link fallback=setup' >&2 ;;
        esac
    else
        echo 'latc: RAM link fallback=setup' >&2
    fi
fi

reuse_plan_cfg=${LATC_REUSE_PLAN_CFG:-0}
case "$reuse_plan_cfg" in 0|1) ;; *) echo 'latc: invalid LATC_REUSE_PLAN_CFG' >&2; exit 2 ;; esac
if [ "$prepacked" -eq 1 ]; then
    test -s "$work/module.S"
    test -s "$work/module.c"
elif [ "$reuse_plan_cfg" -eq 1 ] && [ -z "${LATC_NATIVE_BASE:-}" ]; then
    if [ -z "$tbset" ] || [ -z "$guest" ] || [ -z "${LATC_NATIVE_PLAN_DIRECTORY:-}" ]; then
        echo 'latc: base CFG reuse requires a current job plan, guest and original TB set' >&2
        exit 1
    fi
    "$latc" emit-aot-v2 "$native_image" "$work" --guest "$guest" --tbset "$tbset" \
        --plan-directory "$LATC_NATIVE_PLAN_DIRECTORY" \
        --translation-config "${LATC_SINGLE_GEN_CONFIG_VERIFY:-$LATC_NATIVE_PLAN_DIRECTORY.config}" >/dev/null
elif [ -n "$tbset" ]; then
    "$latc" emit-aot-v2 "$native_image" "$work" "$guest" "$tbset" >/dev/null
elif [ -n "$guest" ]; then
    "$latc" emit-aot-v2 "$native_image" "$work" "$guest" >/dev/null
else
    "$latc" emit-aot-v2 "$native_image" "$work" >/dev/null
fi
if [ -n "${LATC_SINGLE_GEN_PUBLISH_REQUESTS:-}" ]; then
    test -n "${LATC_SINGLE_GEN_CONFIG_VERIFY:-}"
    cp -- "$LATC_SINGLE_GEN_PUBLISH_REQUESTS" "$work/published-requests.bin"
    printf '\n.section .lat.aot.requests,"",@progbits\n.incbin "published-requests.bin"\n' \
        >>"$work/module.S"
fi
report_timing emit_aot_v2
link_phase_start=0
if [ "$timing" -eq 1 ]; then
    link_phase_start=$(date +%s%N)
fi
(
    cd "$work"
    umask 022
    step_start=$link_phase_start
    "${CC:-cc}" -I"$include_dir" -O2 -fPIC -c -o module-meta.o module.c
    step_end=$(date +%s%N)
    report_duration module_meta_compile "$step_start" "$step_end"
    step_start=$step_end
    if [ -n "$ram_object" ]; then
        ln -s -- "$ram_object" module-text.o
        prlimit --fsize="$ram_limit:$ram_limit" -- \
            "${CC:-cc}" -I"$include_dir" -fPIC -c -o module-text.o module.S
        test -L module-text.o && test -s "$ram_object" || exit 1
        chmod 0400 "$ram_object"
        mount -o remount,ro,nodev,nosuid,noexec "${ram_object%/*}"
        exec 8<"$ram_object"
        rm -- module-text.o
        ln -s /proc/self/fd/8 module-text.o
        test "$ram_object" -ef module-text.o
        echo 'latc: RAM link object assembled' >&2
    else
        "${CC:-cc}" -I"$include_dir" -fPIC -c -o module-text.o module.S
    fi
    step_end=$(date +%s%N)
    report_duration module_text_compile "$step_start" "$step_end"
    step_start=$step_end
    build_id=sha1
    if [ "$prepacked" -eq 1 ]; then
        # Single-generation caches verify the final module SHA-256 separately.
        # Keep a 20-byte debug ID without making ld hash the whole module.
        random_bytes=$(od -An -v -N20 -tx1 /dev/urandom)
        random_id=$(printf '%s' "$random_bytes" | tr -d '[:space:]')
        if [ "${#random_id}" -ne 40 ]; then
            echo 'latc: could not generate module GNU Build ID' >&2
            exit 1
        fi
        build_id=0x$random_id
    fi
    # Linker relaxation changes local-dispatch windows and PC-map offsets.
    "${CC:-cc}" -shared -nostdlib -Wl,--no-relax \
      -Wl,-z,defs -Wl,-z,now -Wl,-z,relro -Wl,-z,separate-code \
      -Wl,--unique=.text.lat.tu -Wl,--unique=.rodata.lat.tb \
      -Wl,--unique=.rodata.lat.guest \
      -Wl,--unique=.rodata.lat.map \
      -Wl,--unique=.rodata.lat.local \
      -Wl,--unique=.data.rel.ro.lat.module \
      -Wl,--version-script="$script_dir/../aot-v2/compiler/module.map" \
      -Wl,--build-id="$build_id" -L"$runtime_dir" -Wl,--no-as-needed \
      -l:liblat-aot-runtime.so.2 -o "$output" module-meta.o module-text.o
    step_end=$(date +%s%N)
    report_duration module_linker "$step_start" "$step_end"
)
chmod_start=0
if [ "$timing" -eq 1 ]; then
    chmod_start=$(date +%s%N)
fi
chmod go-w "$output"
chmod_end=$(date +%s%N)
report_duration module_protect "$chmod_start" "$chmod_end"
if [ "$timing" -eq 1 ]; then
    timing_now=$(date +%s%N)
    echo "latc: compile timing source=$timing_source link_total_ms=$(((timing_now - timing_start) / 1000000))" >&2
fi
