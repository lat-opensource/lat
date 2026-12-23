#!/bin/sh
set -eu

script=$1
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-native-direct-test.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

printf guest >"$work/guest"
printf '%s\n' explicit-tbset >"$work/input.tbset"

cat >"$work/runner" <<'EOF'
#!/bin/sh
set -eu
printf '%s\n' "$@" >"$FAKE_ARGS"
output=
while [ "$#" -gt 0 ]; do
    if [ "$1" = --output ]; then
        output=$2
        shift 2
    else
        shift
    fi
done
test -n "$output"
printf native-image >"$output"
EOF
chmod +x "$work/runner"

FAKE_ARGS="$work/args" LATC_NATIVE_IMAGE_OUT="$work/native-image" \
    "$script" "$work/unused-latc" "$work/runner" "$work/guest" \
    "$work/unused-output" "$work/input.tbset"
test "$(cat "$work/native-image")" = native-image
test ! -e "$work/unused-output"
python3 - "$work/args" "$work/guest" "$work/input.tbset" \
    "$work/native-image" <<'PY'
from pathlib import Path
import sys

args = Path(sys.argv[1]).read_text().splitlines()
assert args == [
    '--latc-aot-v2-provider', '1',
    '--source', sys.argv[2],
    '--tbset', sys.argv[3],
    '--output', sys.argv[4],
], args
PY

env -u LATC_NATIVE_IMAGE_OUT FAKE_ARGS="$work/fallback-args" \
    "$script" "$work/unused-latc" "$work/runner" "$work/guest" \
    "$work/fallback.native" "$work/input.tbset"
test "$(cat "$work/fallback.native")" = native-image
test ! -e "$work/unused-output"

if "$script" "$work/unused-latc" "$work/runner" "$work/guest" \
    "$work/unused-output" >/dev/null 2>&1; then
    echo "compile-aot.sh accepted a request without a TB set" >&2
    exit 1
fi
if LATC_SHARED_STAGE1_BUNDLE="$work/old-stage1" \
    "$script" "$work/unused-latc" "$work/runner" "$work/guest" \
    "$work/unused-output" "$work/input.tbset" >/dev/null 2>&1; then
    echo "compile-aot.sh accepted a shared Stage1 bundle" >&2
    exit 1
fi
printf 'test-compile-aot-native-direct: PASS\n'
