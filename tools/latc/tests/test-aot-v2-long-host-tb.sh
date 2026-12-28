#!/bin/sh
set -eu

if [ "$#" -ne 5 ]; then
    echo "usage: $0 LATC RUNNER RUNTIME_DIR X86_GUEST WORKDIR" >&2
    exit 2
fi
latc=$1
runner=$2
runtime=$3
guest=$4
work=$5
mkdir -p "$work/tmp"
export TMPDIR=$work/tmp LD_LIBRARY_PATH=$runtime
scripts=$(CDPATH= cd -- "$(dirname "$0")/../scripts" && pwd)
"$latc" emit-static-tbset "$guest" -o "$work/requested.tbset"
LATC_TBSET_SELECTION=exact-static LATC_NATIVE_OUTPUT="$work/long.native" \
    "$scripts/compile-aot-v2-module.sh" --static-tbset "$latc" "$runner" \
    "$guest" "$runtime" "$work/long.so" "$work/requested.tbset"
"$latc" inspect-native --json "$work/long.native" >"$work/native.json"
python3 - "$work/native.json" <<'PY'
import json
import sys
with open(sys.argv[1]) as f:
    assert json.load(f)["code_size"] > 65535
PY
"$latc" missing-module-tbset "$work/long.so" "$work/requested.tbset" -o "$work/missing.tbset" >"$work/missing.txt"
grep -qx 'missing_tb_keys=0' "$work/missing.txt"
status=0
LATX_AOT=0 LATX_AOT_V2=1 LATX_AOT_V2_AUTOSTART=0 LATC_DISABLE_PRETRANSLATE=1 \
LATX_AOT_V2_MODULE="$work/long.so" LATX_AOT_V2_SOURCE="$guest" LATC_STRICT_FILE_AOT=1 \
    "$runner" "$guest" >"$work/stdout" 2>"$work/stderr" || status=$?
test "$status" -eq 42
echo 'test-aot-v2-long-host-tb: PASS'
