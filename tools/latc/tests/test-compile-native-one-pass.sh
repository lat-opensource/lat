#!/bin/sh
set -eu

script=$1
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/latc-one-pass-test.XXXXXX")
trap 'rm -rf "$work"' EXIT HUP INT TERM

printf guest >"$work/guest"
python3 "$script_dir/tb_key_set.py" "$work/guest" \
    "$work/input.tbset" 0x1000:0x3

cat >"$work/runner" <<'EOF'
#!/bin/sh
set -eu
printf 'run\n' >>"$FAKE_RUN_COUNT"
{
    printf '0x401000 0x1\n'
    printf '0x402000 0x3\n'
} >"$LATC_NATIVE_MISSING_OUT"
exit 1
EOF
chmod +x "$work/runner"

set +e
FAKE_RUN_COUNT="$work/run-count" \
    "$script" "$work/unused-latc" "$work/runner" "$work/guest" \
    "$work/output" "$work/input.tbset" >"$work/stdout" 2>"$work/stderr"
status=$?
set -e

test "$status" -ne 0
test "$(wc -l <"$work/run-count")" -eq 1
grep -q '0x401000 0x1' "$work/stderr"
grep -q '0x402000 0x3' "$work/stderr"
! grep -q 'supplement round' "$work/stderr"
printf 'test-compile-native-one-pass: PASS\n'
