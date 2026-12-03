#!/bin/sh
set -eu

emulator=$(readlink -f "$1")
source_file=$(readlink -f "$2")
workdir=$(mktemp -d)
trap 'rm -rf "$workdir"' EXIT HUP INT TERM

if command -v clang-19 >/dev/null 2>&1; then
    clang=clang-19
elif command -v clang >/dev/null 2>&1; then
    clang=clang
else
    echo "SKIP: clang is required to build the i386 guest"
    exit 77
fi
if ! "$clang" --target=i386-linux-gnu -fuse-ld=lld -nostdlib -static \
        -Wl,--build-id=none -x assembler /dev/null \
        -o "$workdir/linker-check" >/dev/null 2>&1; then
    echo "SKIP: clang with ld.lld is required to build the i386 guest"
    exit 77
fi

"$clang" --target=i386-linux-gnu -fuse-ld=lld -nostdlib -static \
    -Wl,--build-id=none "$source_file" \
    -o "$workdir/signal-direction-flag-i386"

set +e
timeout -s KILL 10 env LATX_AOT=0 LATX_KZT=0 LATX_MT=0 \
    "$emulator" "$workdir/signal-direction-flag-i386"
status=$?
set -e

case $status in
0) ;;
2) echo "FAIL: rt_sigaction setup failed" >&2 ;;
3) echo "FAIL: DF was not cleared at signal-handler entry" >&2 ;;
4) echo "FAIL: interrupted DF was not preserved in ucontext_t" >&2 ;;
*) echo "FAIL: unexpected guest exit status $status" >&2 ;;
esac
exit "$status"
