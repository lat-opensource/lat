#!/bin/sh
set -eu
ulimit -c 0

emulator=$1
source_file=$2
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT HUP INT TERM

if command -v clang-19 >/dev/null 2>&1; then
    clang=clang-19
elif command -v clang >/dev/null 2>&1; then
    clang=clang
else
    echo "SKIP: clang is required to build the x86_64 guest"
    exit 77
fi
if ! command -v ld.lld >/dev/null 2>&1; then
    echo "SKIP: ld.lld is required to build the x86_64 guest"
    exit 77
fi

"$clang" --target=x86_64-linux-gnu -fuse-ld=lld -nostdlib -static \
    -Wl,--build-id=none "$source_file" -o "$workdir/i386-compat-high-return"

set +e
LATX_AOT=0 LATX_KZT=0 timeout -s KILL 10 \
    "$emulator" "$workdir/i386-compat-high-return"
ret=$?
set -e

case $ret in
0) echo "PASS: 32-bit compatibility RET to an address above 2 GiB" ;;
10) echo "FAIL: mapping a compatibility stack failed" >&2 ;;
11) echo "FAIL: mapping a high executable page failed" >&2 ;;
*) echo "FAIL: unexpected guest status $ret" >&2 ;;
esac

test "$ret" -eq 0
