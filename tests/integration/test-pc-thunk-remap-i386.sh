#!/bin/sh
set -eu

emulator=$1
source_file=$2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM

guest=${LATX_PC_THUNK_I386_FIXTURE:-}
if [ -z "$guest" ]; then
    if command -v clang-19 >/dev/null 2>&1; then
        clang=clang-19
    elif command -v clang >/dev/null 2>&1; then
        clang=clang
    else
        echo "SKIP: clang or a prebuilt i386 fixture is required"
        exit 77
    fi
    guest=$work/guest
    "$clang" --target=i386-linux-gnu -fuse-ld=lld -nostdlib -static \
        -Wl,--build-id=none "$source_file" -o "$guest"
fi

# mov (%esp), %eax; ret  and  mov $42, %eax; ret
printf '\213\004\044\303' > "$work/thunk"
printf '\270\052\000\000\000\303' > "$work/replacement"
truncate -s 16384 "$work/thunk" "$work/replacement"

timeout 10s env LATX_AOT=0 LATX_KZT=0 \
    "$emulator" "$guest" "$work/thunk" "$work/replacement"
echo "PASS: remapped i386 thunk executes the replacement function"
