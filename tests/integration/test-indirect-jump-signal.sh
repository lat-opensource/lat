#!/bin/sh
set -eu

emulator=$1
source_file=$2
guest=${LATX_INDIRECT_SIGNAL_GUEST:-}
if [ -z "$guest" ]; then
    workdir=$(mktemp -d)
    trap 'rm -rf "$workdir"' EXIT HUP INT TERM
    guest=$workdir/indirect-jump-signal
    if command -v clang-19 >/dev/null 2>&1; then
        clang=clang-19
    elif command -v clang >/dev/null 2>&1; then
        clang=clang
    else
        echo 'SKIP: clang is required to build the x86_64 guest'
        exit 77
    fi
    "$clang" --target=x86_64-linux-gnu -fuse-ld=lld -nostdlib -static \
        -Wl,--build-id=none "$source_file" -o "$guest"
fi

ulimit -c 0
timeout 10s env LATX_AOT=0 LATX_AOT_V2=0 LATX_KZT=0 "$emulator" "$guest"
echo 'PASS: periodic signals interrupt a chained indirect jump'
